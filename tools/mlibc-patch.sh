#!/bin/sh
# What VEL OS changes in mlibc's own sources (the Makefile runs it before every build of libc; a second run changes nothing).
# usage: mlibc-patch.sh <mlibc source directory>
set -eu
cd "$1/options"

# wait3 is wait4 for any child, not a warning on every script's screen
sed -i '/wait3() is not implemented/,+1d; /^pid_t wait3/,/^}/{/(void) rusage/d; s/return waitpid(-1, status, options);/return wait4(-1, status, options, rusage);/}' posix/generic/sys-wait.cpp

# semaphores shared between processes: a futex in shared memory is one for all of them, so they need nothing more (M45b)
sed -i '/^	if (pshared) {/,/^	}/d' posix/generic/semaphore.cpp

# fflush(NULL) and popen() threw away what was read from a pipe and not used yet
f=ansi/generic/file-io.cpp
grep -q '__offset != __valid_limit) return post_flush' $f ||
	sed -i '/^int abstract_file::flush() {/,/^}/s/^	purge();/	if (_type == stream_type::pipe_like \&\& __offset != __valid_limit) return post_flush();\n&/' $f

# getopt: an option's argument may start with "-" ("-o -x", as on Linux), and after "-ab" the next word starts at its first letter
f=internal/generic/getopt.cpp
sed -i "s/ && required && argv\[optind + 1\]\[0\] != '-') {/ \&\& required) {/" $f
grep -q 'optind++, __optpos = 1' $f || perl -0pi -e '
	s/(return colon \? .:. : .\?.;\n\t+\}\n\t+)optind\+\+;(\n\t+\} else \{\n\t+if\(arg\[i\+1\]\))/$1optind++, __optpos = 1;$2/ or die "getopt 1";
	s/(\} else if\(arg\[i\]\) \{\n\t+)optind\+\+;/$1optind++, __optpos = 1;/ or die "getopt 2"' $f

# preadv and pwritev ended the program: pread and pwrite, one buffer after the other
f=posix/generic/sys-uio.cpp
if ! grep -q "VEL OS" $f; then
	sed -i '/^ssize_t p\(readv\|writev\)(int, const struct iovec/,/^}/d' $f
	for v in "preadv pread" "pwritev pwrite"; do
		cat >> $f <<X

// VEL OS
ssize_t ${v% *}(int fd, const struct iovec *iovs, int iovc, off_t offset) {
	ssize_t done = 0;
	for (int i = 0; i < iovc; i++) {
		if (iovs[i].iov_len == 0)
			continue;
		ssize_t n = ${v#* }(fd, iovs[i].iov_base, iovs[i].iov_len, offset + done);
		if (n < 0)
			return done > 0 ? done : -1;
		done += n;
		if ((size_t)n < iovs[i].iov_len)
			break;
	}
	return done;
}
X
	done
fi

# mktemp ended the program; Swift's Foundation names its temporary files with it
f=ansi/generic/stdlib.cpp
if ! grep -q "VEL OS: mktemp" $f; then
	sed -i '/^char \*mktemp(char \*) {/,/^}/d' $f
	cat >> $f <<'X'

// VEL OS: mktemp
#include <string.h>
#include <unistd.h>
char *mktemp(char *path) {
	size_t n = strlen(path);
	if (n >= 6 && !memcmp(path + n - 6, "XXXXXX", 6)) {
		for (int tries = 0; tries < 100; tries++) {
			unsigned char random[6];
			if (getentropy(random, sizeof(random)) < 0)
				break;
			for (int i = 0; i < 6; i++)
				path[n - 6 + i] = "abcdefghijklmnopqrstuvwxyz012345"[random[i] & 31];
			if (access(path, F_OK) < 0 && errno == ENOENT)
				return path;
		}
	} else
		errno = EINVAL;
	*path = 0;
	return path;
}
X
fi

# aarch64 (M44): lld leaves the first GOT entry empty there, so ld.so finds where it was loaded as on RISC-V
sed -i '/^uintptr_t getLdsoBase() {/,/^}/{s/ || defined(__aarch64__)//; s/^#elif defined(__riscv)$/#elif defined(__riscv) || defined(__aarch64__)/}' rtld/generic/main.cpp

# readdir ended the program when the kernel could not read the directory (a FUSE filesystem whose program is gone): NULL and errno,
# as POSIX says. __ent_limit may hold anything then
f=posix/generic/dirent.cpp
sed -i '/^struct dirent \*readdir(/,/^}/s|__ensure(!"mlibc::sys_read_entries() failed");|return dir->__ent_limit = dir->__ent_next = 0, errno = e, nullptr;|
	s|__ensure(!"mlibc::sys_read_entries() failed");|return dir->__ent_limit = dir->__ent_next = 0, e;|' $f
grep -q "errno = e, nullptr" $f

# a mutex was taken with its waiters bit set at once, so every unlock made a system call. Only a waiter sets it now, as in
# mlibc/lock.hpp: an unlock wakes all of them, and those that must wait on set it again
f=internal/generic/threads.cpp
sed -i 's/&expected, this_tid | __mlibc_mutex::mutex_waiters_bit, false,/\&expected, this_tid, false,/' $f
! grep -q "this_tid | __mlibc_mutex::mutex_waiters_bit" $f

# every scanf, "%s" too, began with storing the constants of %f as 80-bit floats, which QEMU without KVM may write into another
# program's page (docs/DEVELOPMENT.md, "Emulator bugs"). The compiler moves no asm volatile, so now they are made where a number is read
f=ansi/generic/stdio.cpp
if ! grep -q "VEL OS: late" $f; then
	sed -i 's|^void store_float(void \*dest, .*|static inline long double late(float f) { asm volatile("" : "+m"(f)); return f; } // VEL OS: late\n\n&|
		s/^\(\t*long double divisor = \)10;/\1late(10);/; s/^\(\t*divisor = \)16;/\1late(16);/
		s/divisor \*= base;/divisor *= late(base);/; s/result = result \* base + character_value;/result = result * late(base) + character_value;/
		s/store_float(dest, type, NAN);/store_float(dest, type, late(NAN));/
		s/store_float(dest, type, is_negative ? -INFINITY : INFINITY);/store_float(dest, type, late(is_negative ? -INFINITY : INFINITY));/' $f
	[ "$(grep -c '[( ]late(' $f)" = 7 ]
fi

# mktime was timegm: it took local times for UTC, and set neither the weekday nor what was out of range
f=ansi/generic/time.cpp
if ! grep -q "VEL OS: mktime" $f; then
	sed -i '/^time_t mktime(struct tm \*tm) {/,/^}/d; s/return mktime(&t);/return timegm(\&t);/
		s/^\t\tmktime(&t);/\t\t{ time_t at = timegm(\&t); gmtime_r(\&at, \&t); }/' $f # a zone's own rules: UTC, and the weekday
	cat >> $f <<'X'

// VEL OS: mktime
time_t mktime(struct tm *tm) {
	int months = tm->tm_mon % 12 < 0 ? tm->tm_mon % 12 + 12 : tm->tm_mon % 12;
	tm->tm_year += (tm->tm_mon - months) / 12;
	tm->tm_mon = months;
	time_t wall = timegm(tm), t[2];
	bool right[2];
	int dst[2];
	for (int i = 0; i < 2; i++) { // with the offset of the day before, then of the day after: they differ when the clocks change
		struct tm at;
		time_t near = wall + (i ? 86400 : -86400);
		localtime_r(&near, &at);
		t[i] = wall - at.tm_gmtoff;
		localtime_r(&t[i], &at);
		right[i] = t[i] + at.tm_gmtoff == wall;
		dst[i] = at.tm_isdst > 0;
	}
	// an hour that comes twice: the one tm_isdst asks for, else the first. One that is left out: an hour later
	int pick = right[0] && right[1] ? tm->tm_isdst >= 0 && dst[0] != (tm->tm_isdst > 0) && dst[1] == (tm->tm_isdst > 0) : !right[0] && right[1];
	time_t result = t[pick];
	localtime_r(&result, tm);
	return result;
}
X
fi
