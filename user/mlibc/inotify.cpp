// inotify (M50a's, pulled forward): the kernel's SYS_INOTIFY_* calls under Linux's names (include/sys/inotify.h)
#include <errno.h>
#include <sys/inotify.h>

#define VELOS_LIBC
#include <velos/syscall.h>
#include "syscall.hpp"

namespace {

int result(long r) {
	if (r < 0) {
		errno = (int)-r;
		return -1;
	}
	return (int)r;
}

} // namespace

extern "C" int inotify_init1(int flags) { return result(syscall6(SYS_INOTIFY_INIT, flags, 0, 0)); }
extern "C" int inotify_init(void) { return inotify_init1(0); }
extern "C" int inotify_add_watch(int fd, const char *path, uint32_t mask) { return result(syscall6(SYS_INOTIFY_ADD, fd, (long)path, (long)mask)); }
extern "C" int inotify_rm_watch(int fd, int wd) { return result(syscall6(SYS_INOTIFY_RM, fd, wd, 0)); }
