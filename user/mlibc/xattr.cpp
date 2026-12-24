// extended attributes (M54b): SYS_GETXATTR and SYS_SETXATTR under Linux's names (include/sys/xattr.h)
#include <errno.h>
#include <sys/xattr.h>

#define VELOS_LIBC
#include <velos/syscall.h>

namespace {

long call(long n, const char *path, long fd, const char *name, const void *value, size_t size, long flags) {
	long ret;
	register long r10 asm("r10") = (long)value, r8 asm("r8") = (long)size, r9 asm("r9") = flags;
	asm volatile("syscall" : "=a"(ret) : "a"(n), "D"(path), "S"(fd), "d"(name), "r"(r10), "r"(r8), "r"(r9)
	             : "rcx", "r11", "memory");
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	return ret;
}

// a NULL path would mean the descriptor, a NULL name the list
bool null(const void *p) { return p == nullptr ? (errno = EFAULT, true) : false; }

constexpr long LINK = 0x100, REMOVE = 0x200;

} // namespace

#define SET(path, fd, name, ...) (null(name) ? -1 : (int)call(SYS_SETXATTR, path, fd, name, __VA_ARGS__))
#define GET(path, fd, name, ...) (null(name) ? -1 : call(SYS_GETXATTR, path, fd, name, __VA_ARGS__))

extern "C" {
int setxattr(const char *p, const char *n, const void *v, size_t s, int f) { return null(p) ? -1 : SET(p, -1, n, v, s, f & 3); }
int lsetxattr(const char *p, const char *n, const void *v, size_t s, int f) { return null(p) ? -1 : SET(p, -1, n, v, s, (f & 3) | LINK); }
int fsetxattr(int fd, const char *n, const void *v, size_t s, int f) { return SET(nullptr, fd, n, v, s, f & 3); }
ssize_t getxattr(const char *p, const char *n, void *v, size_t s) { return null(p) ? -1 : GET(p, -1, n, v, s, 0); }
ssize_t lgetxattr(const char *p, const char *n, void *v, size_t s) { return null(p) ? -1 : GET(p, -1, n, v, s, LINK); }
ssize_t fgetxattr(int fd, const char *n, void *v, size_t s) { return GET(nullptr, fd, n, v, s, 0); }
ssize_t listxattr(const char *p, char *l, size_t s) { return null(p) ? -1 : call(SYS_GETXATTR, p, -1, nullptr, l, s, 0); }
ssize_t llistxattr(const char *p, char *l, size_t s) { return null(p) ? -1 : call(SYS_GETXATTR, p, -1, nullptr, l, s, LINK); }
ssize_t flistxattr(int fd, char *l, size_t s) { return call(SYS_GETXATTR, nullptr, fd, nullptr, l, s, 0); }
int removexattr(const char *p, const char *n) { return null(p) ? -1 : SET(p, -1, n, nullptr, 0, REMOVE); }
int lremovexattr(const char *p, const char *n) { return null(p) ? -1 : SET(p, -1, n, nullptr, 0, REMOVE | LINK); }
int fremovexattr(int fd, const char *n) { return SET(nullptr, fd, n, nullptr, 0, REMOVE); }
}
