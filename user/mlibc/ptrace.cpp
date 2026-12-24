// ptrace (M62): the kernel's SYS_PTRACE under Linux's name (include/sys/ptrace.h)
#include <errno.h>
#include <stdarg.h>
#include <sys/ptrace.h>
#include <sys/types.h>

#define VELOS_LIBC
#include <velos/syscall.h>
#include "syscall.hpp"

extern "C" long ptrace(int op, ...) {
	va_list ap;
	va_start(ap, op);
	long pid = va_arg(ap, pid_t);
	void *addr = va_arg(ap, void *);
	void *data = va_arg(ap, void *);
	va_end(ap);

	long word = 0; // the PEEK requests return what they read: the kernel stores it
	bool peek = op >= PTRACE_PEEKTEXT && op <= PTRACE_PEEKUSER;
	long ret = syscall6(SYS_PTRACE, op, pid, (long)addr, (long)(peek ? &word : data));
	if (ret < 0) {
		errno = (int)-ret;
		return -1;
	}
	if (peek)
		errno = 0; // -1 may be the word
	return peek ? word : ret;
}
