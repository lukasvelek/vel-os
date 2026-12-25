// mlibc's system layer for VEL OS: each sysdep turns a libc request into our system calls
// (kernel/core/syscall.h, installed as <velos/syscall.h>). mlibc's own headers use the Linux
// ABI (abis/linux), so errno, signal and flag numbers match the kernel's; only structures
// (stat, dirent, sigaction, signal masks) are translated here. Sysdeps return 0 or an errno.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <sys/select.h>
#include <sched.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <termios.h>
#include <bits/ensure.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/tcb.hpp>

#define VELOS_LIBC
#include <velos/syscall.h>
#include "syscall.hpp"

#ifndef TIOCGPGRP // termios.h defines these only for some option sets; Linux values
#define TIOCGPGRP 0x540F
#define TIOCSPGRP 0x5410
#endif

namespace {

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
		case SYS_STAT_BLK:  out->st_mode = S_IFBLK; break;
		case SYS_STAT_FILE: out->st_mode = S_IFREG; break;
		case SYS_STAT_SOCKET: out->st_mode = S_IFSOCK; break;
		case SYS_STAT_LINK: out->st_mode = S_IFLNK; break;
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
#ifdef __aarch64__
	// variant 1 TLS: the thread pointer is 16 bytes before the variables, which follow the Tcb
	asm volatile("msr tpidr_el0, %0" :: "r"((uintptr_t)pointer + sizeof(Tcb) - TP_TCB_OFFSET));
	return 0;
#else
	return err(sc(SYS_SET_FS_BASE, pointer));
#endif
}

int Sysdeps<FutexWait>::operator()(int *pointer, int expected, const struct timespec *time) {
	unsigned long ns = ~0UL; // no timeout
	if (time != nullptr)
		ns = time->tv_sec < 0 ? 0 : time->tv_sec >= 18000000000L ? ~0UL - 1 : (unsigned long)time->tv_sec * 1000000000 + time->tv_nsec;
	return err(sc(SYS_FUTEX, pointer, SYS_FUTEX_WAIT, expected, ns));
}

int Sysdeps<FutexWake>::operator()(int *pointer, bool all) {
	return err(sc(SYS_FUTEX, pointer, SYS_FUTEX_WAKE, all ? 0x7fffffff : 1));
}

pid_t Sysdeps<GetTid>::operator()() {
	return (pid_t)sc(SYS_GETTID);
}

pid_t Sysdeps<FutexTid>::operator()() {
	return (pid_t)sc(SYS_GETTID);
}

int Sysdeps<Tgkill>::operator()(int pid, int tid, int sig) {
	return err(sc(SYS_TGKILL, pid, tid, sig));
}

// signal masks are per thread (M26b): sigprocmask is pthread_sigmask
int Sysdeps<ThreadSigmask>::operator()(int how, const sigset_t *__restrict set, sigset_t *__restrict retrieve) {
	return sysdep<Sigprocmask>(how, set, retrieve);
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

int Sysdeps<Mlock>::operator()(const void *pointer, size_t size) {
	return err(sc(SYS_MLOCK, pointer, size, 1));
}

int Sysdeps<Munlock>::operator()(const void *pointer, size_t size) {
	return err(sc(SYS_MLOCK, pointer, size, 0));
}

int Sysdeps<Mlockall>::operator()(int flags) {
	return flags == 0 ? EINVAL : err(sc(SYS_MLOCK, flags, 0, 2));
}

int Sysdeps<Munlockall>::operator()() {
	return err(sc(SYS_MLOCK, 0, 0, 2));
}

int Sysdeps<VmUnmap>::operator()(void *pointer, size_t size) {
	return err(sc(SYS_MUNMAP, pointer, size));
}

// The *at calls: a path relative to a directory fd -> an absolute one, from the path the kernel kept when the
// directory was opened (SYS_FDPATH). shortcut: a directory renamed while open leaves the old path; give the kernel
// real *at calls if a program depends on that
static int resolve_at(int dirfd, const char **path, char *buf, size_t size) {
	if ((*path)[0] == '/' || dirfd == AT_FDCWD)
		return 0;
	long n = sc(SYS_FDPATH, dirfd, buf, size);
	if (n < 0)
		return (int)-n;
	if ((*path)[0] == '\0') { // AT_EMPTY_PATH: the file itself (fchown, fchmod, futimens)
		buf[n < (long)size ? n : (long)size - 1] = '\0';
		*path = buf;
		return 0;
	}
	if ((size_t)n + strlen(*path) + 2 > size)
		return ENAMETOOLONG;
	buf[n] = '/';
	memcpy(buf + n + 1, *path, strlen(*path) + 1);
	*path = buf;
	return 0;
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

int Sysdeps<Mkdirat>::operator()(int dirfd, const char *path, mode_t mode) {
	char joined[512];
	if (int e = resolve_at(dirfd, &path, joined, sizeof(joined)))
		return e;
	return err(sc(SYS_MKDIR, path, mode));
}

int Sysdeps<Chmod>::operator()(const char *path, mode_t mode) {
	return err(sc(SYS_CHMOD, path, mode));
}

// AT_SYMLINK_NOFOLLOW on a symlink: never its target. shortcut: a link has no mode, owner or times that can be set
static bool link_itself(const char *path, int flags) {
	char c;
	return (flags & AT_SYMLINK_NOFOLLOW) && sc(SYS_READLINK, path, &c, 1) >= 0;
}

int Sysdeps<Fchmodat>::operator()(int dirfd, const char *path, mode_t mode, int flags) {
	char joined[512];
	if (int e = resolve_at(dirfd, &path, joined, sizeof(joined)))
		return e;
	if (link_itself(path, flags))
		return EOPNOTSUPP;
	return err(sc(SYS_CHMOD, path, mode));
}

int Sysdeps<Fchmod>::operator()(int fd, mode_t mode) { // M37f: by the path the file was opened by
	char buf[512];
	const char *path = "";
	if (int e = resolve_at(fd, &path, buf, sizeof(buf)))
		return e;
	return err(sc(SYS_CHMOD, path, mode));
}

// M37f: utimensat and futimens (pathname NULL); whole seconds
int Sysdeps<Utimensat>::operator()(int dirfd, const char *pathname, const struct timespec times[2], int flags) {
	char joined[512];
	const char *path = pathname ? pathname : "";
	if (int e = resolve_at(dirfd, &path, joined, sizeof(joined)))
		return e;
	if (link_itself(path, flags))
		return 0;
	long t[2] = { SYS_UTIME_NOW, SYS_UTIME_NOW };
	for (int i = 0; times && i < 2; i++)
		t[i] = times[i].tv_nsec == UTIME_NOW ? SYS_UTIME_NOW : times[i].tv_nsec == UTIME_OMIT ? SYS_UTIME_OMIT : times[i].tv_sec;
	return err(sc(SYS_UTIMENS, path, t[0], t[1]));
}

int Sysdeps<Fchownat>::operator()(int dirfd, const char *path, uid_t uid, gid_t gid, int flags) {
	char joined[512];
	if (int e = resolve_at(dirfd, &path, joined, sizeof(joined)))
		return e;
	if (link_itself(path, flags))
		return 0;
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
	char joined[512];
	if (int e = resolve_at(dirfd, &path, joined, sizeof(joined)))
		return e;
	return err(sc(SYS_UNLINK, path, flags));
}

int Sysdeps<Ftruncate>::operator()(int fd, size_t size) {
	return err(sc(SYS_FTRUNCATE, fd, size));
}

// shortcut: the block cache writes back, and the kernel can only flush all of it; per-file sync if that's slow
int Sysdeps<Fsync>::operator()(int fd) {
	struct sys_stat st;
	long r = sc(SYS_FSTAT, fd, &st);
	return err(r < 0 ? r : sc(SYS_SYNC));
}

int Sysdeps<Truncate>::operator()(const char *path, off_t length) {
	long fd = sc(SYS_OPEN, path, O_WRONLY, 0);
	if (fd < 0)
		return (int)-fd;
	int e = err(sc(SYS_FTRUNCATE, fd, length));
	sc(SYS_CLOSE, fd);
	return e;
}

int Sysdeps<SetItimer>::operator()(int which, const struct itimerval *value, struct itimerval *old) {
	return which != ITIMER_REAL ? EINVAL : err(sc(SYS_ITIMER, value, old)); // the others count processor time
}

int Sysdeps<GetItimer>::operator()(int which, struct itimerval *value) {
	return which != ITIMER_REAL ? EINVAL : err(sc(SYS_ITIMER, nullptr, value));
}

void Sysdeps<Sync>::operator()() {
	sc(SYS_SYNC);
}

static int space(const char *path, int fd, struct statvfs *out) {
	int64_t s[16]; // Linux's struct statfs: type, block, blocks, free, free to users, files, files free, id, name's length, fragment, flags
	if (long r = sc(SYS_STATFS, path, fd, s); r < 0)
		return (int)-r;
	memset(out, 0, sizeof(*out));
	out->f_bsize = s[1];
	out->f_blocks = s[2];
	out->f_bfree = s[3];
	out->f_bavail = s[4];
	out->f_files = s[5];
	out->f_ffree = out->f_favail = s[6];
	out->f_namemax = s[8];
	out->f_frsize = s[9];
	return 0;
}

int Sysdeps<Statvfs>::operator()(const char *path, struct statvfs *out) {
	return path == nullptr ? EFAULT : space(path, -1, out);
}

int Sysdeps<Fstatvfs>::operator()(int fd, struct statvfs *out) {
	return space(nullptr, fd, out);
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
		ent->d_type = d.type == SYS_STAT_DIR ? DT_DIR : d.type == SYS_STAT_CHR ? DT_CHR : d.type == SYS_STAT_BLK ? DT_BLK
			: d.type == SYS_STAT_LINK ? DT_LNK : d.type == SYS_STAT_SOCKET ? DT_SOCK : DT_REG;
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

int Sysdeps<Stat>::operator()(fsfd_target target, int fd, const char *path, int flags, struct stat *out) {
	struct sys_stat st;
	long r;
	if (target == fsfd_target::fd || (target == fsfd_target::fd_path && path[0] == '\0'))
		r = sc(SYS_FSTAT, fd, &st);
	else {
		char joined[512];
		if (int e = target == fsfd_target::path ? 0 : resolve_at(fd, &path, joined, sizeof(joined)))
			return e;
		r = sc(flags & AT_SYMLINK_NOFOLLOW ? SYS_LSTAT : SYS_STAT, path, &st); // relative paths are the working directory's
	}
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

// "/dev/pts/" and n, or ERANGE
static int pts_name(unsigned n, char *buf, size_t size) {
	char digits[12];
	int k = 0;
	do
		digits[k++] = (char)('0' + n % 10);
	while ((n /= 10) != 0);
	if (size < sizeof("/dev/pts/") + k)
		return ERANGE;
	memcpy(buf, "/dev/pts/", sizeof("/dev/pts/") - 1);
	char *p = buf + sizeof("/dev/pts/") - 1;
	while (k > 0)
		*p++ = digits[--k];
	*p = '\0';
	return 0;
}

// a pty's /dev/pts/N, else the console (GNU make asks, for MAKE_TERMOUT)
int Sysdeps<Ttyname>::operator()(int fd, char *buf, size_t size) {
	if (int e = sysdep<Isatty>(fd))
		return e;
	unsigned n;
	if (sc(SYS_IOCTL, fd, SYS_TIOCGPTN, &n) == 0)
		return pts_name(n, buf, size);
	if (size < sizeof("/dev/tty"))
		return ERANGE;
	memcpy(buf, "/dev/tty", sizeof("/dev/tty"));
	return 0;
}

int Sysdeps<Ptsname>::operator()(int fd, char *buf, size_t size) {
	unsigned n;
	long r = sc(SYS_IOCTL, fd, SYS_TIOCGPTN, &n);
	if (r < 0)
		return (int)-r;
	return pts_name(n, buf, size);
}

int Sysdeps<Unlockpt>::operator()(int fd) {
	int unlock = 0;
	return err(sc(SYS_IOCTL, fd, SYS_TIOCSPTLCK, &unlock));
}

int Sysdeps<SetSid>::operator()(pid_t *sid) {
	long r = sc(SYS_SETSID);
	if (r < 0)
		return (int)-r;
	*sid = (pid_t)r;
	return 0;
}

int Sysdeps<GetSid>::operator()(pid_t pid, pid_t *sid) {
	long r = sc(SYS_GETSID, pid);
	if (r < 0)
		return (int)-r;
	*sid = (pid_t)r;
	return 0;
}

int Sysdeps<Tcgetwinsize>::operator()(int fd, struct winsize *ws) {
	return err(sc(SYS_IOCTL, fd, SYS_TIOCGWINSZ, ws));
}

int Sysdeps<Tcsetwinsize>::operator()(int fd, const struct winsize *ws) {
	return err(sc(SYS_IOCTL, fd, SYS_TIOCSWINSZ, ws));
}

int Sysdeps<Tcflush>::operator()(int fd, int queue) {
	return err(sc(SYS_IOCTL, fd, SYS_TCFLSH, queue));
}

int Sysdeps<Tcdrain>::operator()(int fd) {
	return sysdep<Isatty>(fd); // output is never queued
}

// the kernel takes Linux's requests and structures (terminals, /dev/input's ranges)
int Sysdeps<Ioctl>::operator()(int fd, unsigned long request, void *arg, int *result) {
	long r = sc(SYS_IOCTL, fd, request, arg);
	if (r < 0)
		return (int)-r;
	*result = (int)r;
	return 0;
}

int Sysdeps<Tcgetattr>::operator()(int fd, struct termios *attr) {
	struct sys_termios t;
	long r = sc(SYS_IOCTL, fd, SYS_TCGETS, &t);
	if (r < 0)
		return (int)-r;
	memset(attr, 0, sizeof(*attr));
	attr->c_iflag = t.iflag;
	attr->c_oflag = t.oflag;
	attr->c_cflag = t.cflag;
	attr->c_lflag = t.lflag;
	attr->c_line = t.line;
	memcpy(attr->c_cc, t.cc, sizeof(t.cc) < sizeof(attr->c_cc) ? sizeof(t.cc) : sizeof(attr->c_cc));
	attr->c_ibaud = attr->c_obaud = B38400;
	return 0;
}

int Sysdeps<Tcsetattr>::operator()(int fd, int how, const struct termios *attr) {
	struct sys_termios t;
	memset(&t, 0, sizeof(t));
	t.iflag = attr->c_iflag;
	t.oflag = attr->c_oflag;
	t.cflag = attr->c_cflag;
	t.lflag = attr->c_lflag;
	t.line = attr->c_line;
	memcpy(t.cc, attr->c_cc, sizeof(t.cc) < sizeof(attr->c_cc) ? sizeof(t.cc) : sizeof(attr->c_cc));
	unsigned long request = how == TCSAFLUSH ? SYS_TCSETSF : how == TCSADRAIN ? SYS_TCSETSW : SYS_TCSETS;
	return err(sc(SYS_IOCTL, fd, request, &t));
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
		case F_GETLK:
		case F_SETLK:
		case F_SETLKW: { // mlibc's struct flock has Linux's layout, as struct sys_flock
			long r = sc(SYS_FCNTL, fd, request, va_arg(args, struct flock *));
			if (r < 0)
				return (int)-r;
			*result = 0;
			return 0;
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

int Sysdeps<ClockGetres>::operator()(int clock, time_t *secs, long *nanos) {
	time_t now;
	long part;
	if (int e = sysdep<ClockGet>(clock, &now, &part); e) // no such clock
		return e;
	*secs = 0;
	*nanos = 1;
	return 0;
}

int Sysdeps<ClockGet>::operator()(int clock, time_t *secs, long *nanos) {
	long ns = clock == CLOCK_PROCESS_CPUTIME_ID ? sc(SYS_CPU_TIME, 0) : sc(SYS_CLOCK_GET, clock == CLOCK_REALTIME ? CLOCK_REALTIME : CLOCK_MONOTONIC);
	if (ns < 0)
		return (int)-ns;
	*secs = ns / 1000000000;
	*nanos = ns % 1000000000;
	return 0;
}

int Sysdeps<ClockSet>::operator()(int clock, time_t secs, long nanos) {
	if (clock != CLOCK_REALTIME)
		return EINVAL; // the monotonic clocks can't be set
	if (secs < 0 || nanos < 0 || nanos >= 1000000000)
		return EINVAL;
	return err(sc(SYS_CLOCK_SET, CLOCK_REALTIME, secs * 1000000000L + nanos));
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

// pause(): a sleep no timer ends; a handled signal cuts it short with EINTR (the kernel has no sigsuspend)
int Sysdeps<Pause>::operator()() {
	for (;;) {
		unsigned long left = 0;
		long r = sc(SYS_NANOSLEEP, ~0UL, &left);
		if (r < 0)
			return (int)-r;
	}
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

int Sysdeps<Fchdir>::operator()(int fd) {
	char path[512];
	long n = sc(SYS_FDPATH, fd, path, sizeof(path));
	return n < 0 ? (int)-n : err(sc(SYS_CHDIR, path));
}

int Sysdeps<Rename>::operator()(const char *path, const char *new_path) {
	return err(sc(SYS_RENAME, path, new_path));
}

int Sysdeps<Renameat>::operator()(int olddirfd, const char *old_path, int newdirfd, const char *new_path) {
	char a[512], b[512];
	if (int e = resolve_at(olddirfd, &old_path, a, sizeof(a)))
		return e;
	if (int e = resolve_at(newdirfd, &new_path, b, sizeof(b)))
		return e;
	return err(sc(SYS_RENAME, old_path, new_path));
}

int Sysdeps<Access>::operator()(const char *path, int mode) {
	return err(sc(SYS_ACCESS, path, mode));
}

// shortcut: AT_EACCESS is ignored (the real ids are checked)
int Sysdeps<Faccessat>::operator()(int dirfd, const char *path, int mode, int) {
	char joined[512];
	if (int e = resolve_at(dirfd, &path, joined, sizeof(joined)))
		return e;
	return err(sc(SYS_ACCESS, path, mode));
}

int Sysdeps<Openat>::operator()(int dirfd, const char *path, int flags, mode_t mode, int *fd) {
	char joined[512];
	if (int e = resolve_at(dirfd, &path, joined, sizeof(joined)))
		return e;
	return sysdep<Open>(path, flags, mode, fd);
}

// there are no symlinks: an existing file is not one
int Sysdeps<Readlink>::operator()(const char *path, void *buffer, size_t max_size, ssize_t *length) {
	long r = sc(SYS_READLINK, path, buffer, max_size);
	if (r < 0)
		return (int)-r;
	*length = r;
	return 0;
}

int Sysdeps<Readlinkat>::operator()(int dirfd, const char *path, void *buffer, size_t max_size, ssize_t *length) {
	char joined[512];
	if (int e = resolve_at(dirfd, &path, joined, sizeof(joined)))
		return e;
	return sysdep<Readlink>(path, buffer, max_size, length);
}

int Sysdeps<Link>::operator()(const char *old_path, const char *new_path) {
	return err(sc(SYS_LINK, old_path, new_path));
}

int Sysdeps<Linkat>::operator()(int olddirfd, const char *old_path, int newdirfd, const char *new_path, int) {
	char a[512], b[512];
	if (int e = resolve_at(olddirfd, &old_path, a, sizeof(a)))
		return e;
	if (int e = resolve_at(newdirfd, &new_path, b, sizeof(b)))
		return e;
	return err(sc(SYS_LINK, old_path, new_path)); // shortcut: AT_SYMLINK_FOLLOW is ignored: a link to a symlink links the symlink
}

int Sysdeps<Symlink>::operator()(const char *target, const char *link_path) {
	return err(sc(SYS_SYMLINK, target, link_path));
}

int Sysdeps<Symlinkat>::operator()(const char *target, int dirfd, const char *link_path) {
	char joined[512];
	if (int e = resolve_at(dirfd, &link_path, joined, sizeof(joined)))
		return e;
	return err(sc(SYS_SYMLINK, target, link_path));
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
	if (sc(SYS_RLIMIT, resource, 0, (long)limit) == 0)
		return 0;
	limit->rlim_cur = limit->rlim_max = resource == RLIMIT_STACK ? 8 << 20 : RLIM_INFINITY;
	return 0;
}

int Sysdeps<Sysconf>::operator()(int name, long *value) {
	struct rlimit limit;
	switch (name) {
		case _SC_NPROCESSORS_CONF:
		case _SC_NPROCESSORS_ONLN: *value = sc(SYS_MACHINE, 0); return 0;
		case _SC_PHYS_PAGES: *value = sc(SYS_MACHINE, 1); return 0;
		case _SC_AVPHYS_PAGES: *value = sc(SYS_MACHINE, 2); return 0;
		case _SC_OPEN_MAX:
		case _SC_CHILD_MAX:
			sc(SYS_RLIMIT, name == _SC_OPEN_MAX ? RLIMIT_NOFILE : RLIMIT_NPROC, 0, (long)&limit);
			*value = (long)limit.rlim_cur;
			return 0;
		default: return EINVAL; // the C library's own answer
	}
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

// shortcut: no signal is ever reported pending (the kernel has no call for it); ninja only checks for
// an interrupt it would have got anyway. Add a SYS_SIGPENDING when a program depends on the answer
int Sysdeps<Sigpending>::operator()(sigset_t *set) {
	memset(set, 0, sizeof(*set)); // not sigemptyset: ld.so links these sysdeps too
	return 0;
}

int Sysdeps<Sigaltstack>::operator()(const stack_t *ss, stack_t *oss) {
	return err(sc(SYS_SIGALTSTACK, (long)ss, (long)oss));
}

// shortcut: of the siginfo only si_signo is filled in; the kernel keeps one bit a signal
int Sysdeps<Sigtimedwait>::operator()(const sigset_t *__restrict set, siginfo_t *__restrict info, const struct timespec *__restrict timeout, int *out) {
	long r = sc(SYS_SIGWAIT, to_kernel_mask(set), timeout ? timeout->tv_sec * 1000000000L + timeout->tv_nsec : -1L);
	if (r < 0)
		return (int)-r;
	if (info != nullptr) {
		memset(info, 0, sizeof(*info));
		info->si_signo = (int)r;
	}
	*out = (int)r;
	return 0;
}

// shortcut: the load average reads 0 (the kernel keeps none); cmake and make -l only use it to pace jobs
int Sysdeps<GetLoadavg>::operator()(double *samples) {
	samples[0] = samples[1] = samples[2] = 0;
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

int Sysdeps<Sigsuspend>::operator()(const sigset_t *set) {
	return (int)-sc(SYS_PPOLL, 0, 0, -1, to_kernel_mask(set)); // EINTR once a handler ran
}

int Sysdeps<Fdatasync>::operator()(int fd) {
	return sysdep<Fsync>(fd);
}

int Sysdeps<Msync>::operator()(void *addr, size_t length, int) {
	return err(sc(SYS_MSYNC, addr, length));
}

// shortcut: checked and dropped, the kernel keeps one name per process; give SYS_THREAD a name when a debugger wants it
int Sysdeps<GetSchedparam>::operator()(void *, int *policy, struct sched_param *param) {
	*policy = SCHED_OTHER; // the only one
	param->sched_priority = 0;
	return 0;
}

int Sysdeps<Fadvise>::operator()(int, off_t, off_t, int) {
	return 0; // advice, which may be ignored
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
	if (flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK))
		return EINVAL;
	long r = sc(SYS_ACCEPT4, fd, addr, addr != nullptr ? len : nullptr, flags);
	if (r < 0)
		return (int)-r;
	*newfd = (int)r;
	return 0;
}

// M30b: calls a big program makes and that can be answered without the kernel's help (shortcuts, each)
// shortcut: madvise is only a hint and DONTNEED/FREE do not give the pages back
int Sysdeps<Madvise>::operator()(void *, size_t, int) {
	return 0;
}

void Sysdeps<Yield>::operator()() {
	sc(SYS_NANOSLEEP, 0, 0);
}

int Sysdeps<Flock>::operator()(int fd, int op) {
	long r = sc(SYS_FLOCK, fd, op, 0);
	return r < 0 ? -r : 0;
}

// shortcut: only the kernel's five limits count (descriptors, processes, address space, locked memory, core dumps); others are accepted and ignored
int Sysdeps<SetRlimit>::operator()(int resource, const struct rlimit *limit) {
	if (resource != RLIMIT_NOFILE && resource != RLIMIT_NPROC && resource != RLIMIT_AS && resource != RLIMIT_MEMLOCK && resource != RLIMIT_CORE)
		return 0;
	long r = sc(SYS_RLIMIT, resource, (long)limit, 0);
	return r < 0 ? -r : 0;
}

// shortcut: only time is counted, all of it as user time; count the kernel's apart when a profile needs it
int Sysdeps<GetRusage>::operator()(int who, struct rusage *usage) {
	memset(usage, 0, sizeof(*usage));
	long ns = sc(SYS_CPU_TIME, who == RUSAGE_CHILDREN ? -1 : 0);
	if (ns < 0)
		return (int)-ns;
	usage->ru_utime.tv_sec = ns / 1000000000;
	usage->ru_utime.tv_usec = ns % 1000000000 / 1000;
	return 0;
}

int Sysdeps<SetSockopt>::operator()(int fd, int layer, int number, const void *buffer, socklen_t size) {
	return err(sc(SYS_SETSOCKOPT, fd, layer, number, buffer, size));
}

int Sysdeps<GetSockopt>::operator()(int fd, int layer, int number, void *__restrict buffer, socklen_t *__restrict size) {
	return err(sc(SYS_GETSOCKOPT, fd, layer, number, buffer, size));
}

// epoll and eventfd (M30b): the kernel's struct sys_epoll_event is Linux's packed one, as mlibc's
int Sysdeps<EpollCreate>::operator()(int flags, int *fd) {
	long r = sc(SYS_EPOLL_CREATE, flags);
	if (r < 0)
		return (int)-r;
	*fd = (int)r;
	return 0;
}

int Sysdeps<EpollCtl>::operator()(int epfd, int mode, int fd, struct epoll_event *ev) {
	return err(sc(SYS_EPOLL_CTL, epfd, mode, fd, ev));
}

// shortcut: the signal mask argument is ignored (a signal still ends the wait with EINTR)
int Sysdeps<EpollPwait>::operator()(int epfd, struct epoll_event *ev, int n, int timeout, const sigset_t *sigmask, int *raised) {
	if (sigmask != nullptr) { // wait with the mask until there is something, then take it
		struct pollfd p = { .fd = epfd, .events = POLLIN, .revents = 0 };
		long ready = sc(SYS_PPOLL, &p, 1, timeout, to_kernel_mask(sigmask));
		if (ready < 0)
			return (int)-ready;
		timeout = 0;
	}
	long r = sc(SYS_EPOLL_WAIT, epfd, ev, n, timeout);
	if (r < 0)
		return (int)-r;
	*raised = (int)r;
	return 0;
}

int Sysdeps<TimerfdCreate>::operator()(int clockid, int flags, int *fd) {
	long r = sc(SYS_TIMERFD, clockid, flags);
	if (r < 0)
		return (int)-r;
	*fd = (int)r;
	return 0;
}

int Sysdeps<TimerfdSettime>::operator()(int fd, int flags, const struct itimerspec *value, struct itimerspec *old) {
	return err(sc(SYS_TIMERFD_SET, fd, flags, (long)value, (long)old));
}

int Sysdeps<TimerfdGettime>::operator()(int fd, struct itimerspec *left) {
	return err(sc(SYS_TIMERFD_GET, fd, (long)left));
}

int Sysdeps<EventfdCreate>::operator()(unsigned int initval, int flags, int *fd) {
	long r = sc(SYS_EVENTFD, initval, flags);
	if (r < 0)
		return (int)-r;
	*fd = (int)r;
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

// msghdr and cmsghdr have Linux's layout too; the kernel reads the 32-bit lengths mlibc has
int Sysdeps<MsgSend>::operator()(int fd, const struct msghdr *hdr, int flags, ssize_t *length) {
	long r = sc(SYS_SENDMSG, fd, hdr, flags);
	if (r < 0)
		return (int)-r;
	*length = r;
	return 0;
}

int Sysdeps<MsgRecv>::operator()(int fd, struct msghdr *hdr, int flags, ssize_t *length) {
	long r = sc(SYS_RECVMSG, fd, hdr, flags);
	if (r < 0)
		return (int)-r;
	*length = r;
	return 0;
}

int Sysdeps<Socketpair>::operator()(int domain, int type_and_flags, int proto, int *fds) {
	return err(sc(SYS_SOCKETPAIR, domain, type_and_flags, proto, fds));
}

int Sysdeps<Poll>::operator()(struct pollfd *fds, nfds_t count, int timeout, int *num_events) {
	long r = sc(SYS_POLL, fds, count, timeout);
	if (r < 0)
		return (int)-r;
	*num_events = (int)r;
	return 0;
}

// select as poll. shortcut: the signal mask is ignored (not applied during the wait), no exceptional conditions
static bool sel_get(const fd_set *s, int fd) {
	return s && (((const unsigned long *)s)[fd / 64] >> (fd % 64)) & 1;
}

static void sel_set(fd_set *s, int fd) {
	((unsigned long *)s)[fd / 64] |= 1UL << (fd % 64);
}

int Sysdeps<Pselect>::operator()(int nfds, fd_set *rs, fd_set *ws, fd_set *es, const struct timespec *timeout,
                                 const sigset_t *mask, int *num_events) {
	if (nfds < 0 || nfds > FD_SETSIZE)
		return EINVAL;
	struct pollfd fds[FD_SETSIZE];
	int n = 0;
	for (int fd = 0; fd < nfds; fd++) {
		short ev = (sel_get(rs, fd) ? POLLIN : 0) | (sel_get(ws, fd) ? POLLOUT : 0);
		if (ev)
			fds[n++] = (struct pollfd){ .fd = fd, .events = ev, .revents = 0 };
	}
	long ms = timeout == nullptr ? -1 : timeout->tv_sec * 1000 + (timeout->tv_nsec + 999999) / 1000000;
	long r = mask != nullptr ? sc(SYS_PPOLL, fds, n, ms, to_kernel_mask(mask)) : sc(SYS_POLL, fds, n, ms);
	if (r < 0)
		return (int)-r;
	// only the words nfds reaches, as on Linux: Swift's Foundation passes sets that end there
	size_t used = (size_t)(nfds + 63) / 64 * 8;
	if (rs) memset(rs, 0, used);
	if (ws) memset(ws, 0, used);
	if (es) memset(es, 0, used);
	int count = 0;
	for (int i = 0; i < n; i++) {
		if (rs && (fds[i].events & POLLIN) && (fds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
			sel_set(rs, fds[i].fd);
			count++;
		}
		if (ws && (fds[i].events & POLLOUT) && (fds[i].revents & (POLLOUT | POLLERR))) {
			sel_set(ws, fds[i].fd);
			count++;
		}
	}
	*num_events = count;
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

int Sysdeps<SetEuid>::operator()(uid_t uid) {
	return err(sc(SYS_SETEUID, uid));
}

int Sysdeps<SetEgid>::operator()(gid_t gid) {
	return err(sc(SYS_SETEGID, gid));
}

// supplementary groups (M45a): initgroups reads /etc/group and calls setgroups (root only)
int Sysdeps<SetGroups>::operator()(size_t size, const gid_t *list) {
	return err(sc(SYS_SETGROUPS, size, list)); // gid_t is 32 bits, as the kernel's
}

int Sysdeps<GetGroups>::operator()(size_t size, gid_t *list, int *ret) {
	long r = sc(SYS_GETGROUPS, size, list);
	if (r < 0)
		return (int)-r;
	*ret = (int)r;
	return 0;
}


// System V shared memory (M45b): struct shmid_ds has the kernel's struct sys_shmid_ds layout
int Sysdeps<Shmget>::operator()(int *shm_id, key_t key, size_t size, int shmflg) {
	long r = sc(SYS_SHMGET, key, size, shmflg);
	if (r < 0)
		return (int)-r;
	*shm_id = (int)r;
	return 0;
}

int Sysdeps<Shmat>::operator()(void **seg_start, int shmid, const void *shmaddr, int shmflg) {
	long r = sc(SYS_SHMAT, shmid, shmaddr, shmflg);
	if (r < 0)
		return (int)-r;
	*seg_start = (void *)r;
	return 0;
}

int Sysdeps<Shmdt>::operator()(const void *shmaddr) {
	return err(sc(SYS_SHMDT, shmaddr));
}

int Sysdeps<Shmctl>::operator()(int *idx, int shmid, int cmd, struct shmid_ds *buf) {
	static_assert(sizeof(struct shmid_ds) == sizeof(struct sys_shmid_ds));
	long r = sc(SYS_SHMCTL, shmid, cmd, buf);
	if (r < 0)
		return (int)-r;
	*idx = (int)r;
	return 0;
}
} // namespace mlibc
