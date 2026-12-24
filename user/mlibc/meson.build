# mlibc sysdeps for VEL OS. The Makefile copies this directory to sysdeps/velos in the mlibc
# source tree, links include/abi-bits to mlibc's Linux ABI headers and copies the kernel's
# syscall.h to include/velos/.
sysdep_supported_options = {
	'posix': true,
	'glibc': true, # mlibc's posix code uses a few glibc and bsd extensions (Dl_info, getgrouplist)
	'bsd': true,
	'linux-reboot': true, # reboot(RB_POWER_OFF) for /bin/shutdown
	'linux-epoll': true, # M30b
	'linux-eventfd': true,
	'linux-timerfd': true,
}

# ld.so reserves each library's address range with mmap, so libraries land at random places (ASLR),
# and maps the segments from the file (M26c): every process shares the page cache's pages of libc.so
internal_conf.set10('MLIBC_MMAP_ALLOCATE_DSO', true)
internal_conf.set10('MLIBC_MAP_DSO_SEGMENTS', true)
# M39a: locale files (/usr/lib/locale/C.utf8) and other file windows are mapped; without it mlibc never looks for them
internal_conf.set10('MLIBC_MAP_FILE_WINDOWS', true)

rtld_include_dirs += include_directories('include')
libc_include_dirs += include_directories('include')

# signal.S too, so ld.so's copy of the sysdeps (also in libc.a) defines the same symbols as libc's
rtld_sources += files('sysdeps.cpp', 'signal.S')
libc_sources += files(
	'entry.cpp',
	'sysdeps.cpp',
	'signal.S',
	'thread.cpp', # threads (M26b): the clone stub calls back into libc, so not in ld.so
	'thread.S',
	'ptrace.cpp', # ptrace (M62)
	'inotify.cpp', # inotify (M50a's, pulled forward): mlibc's comes with its whole Linux option
	'xattr.cpp', # extended attributes (M54b)
)

if not no_headers
	abi_headers = [
		'auxv.h', 'blkcnt_t.h', 'blksize_t.h', 'clockid_t.h', 'dev_t.h', 'errno.h', 'fcntl.h',
		'gid_t.h', 'ino_t.h', 'limits.h', 'mode_t.h', 'nlink_t.h', 'pid_t.h', 'seek-whence.h',
		'signal.h', 'stat.h', 'uid_t.h', 'vm-flags.h', 'wait.h', 'riscv-hwprobe.h', 'sigevent.h',
		'sigval.h', 'sa_family_t.h', 'sockaddr_storage.h', 'sig-limits.h', 'suseconds_t.h',
		'access.h', 'socklen_t.h', 'socket.h', 'poll.h', 'resource.h', 'in.h', 'rlim_t.h',
		'utsname.h', 'fd_set.h', 'sem.h', 'time.h', 'ipc.h', 'statvfs.h', 'fsblkcnt_t.h',
		'fsfilcnt_t.h', 'shm.h', 'termios.h', 'msg.h', 'mqueue.h', 'utmp-defines.h', 'utmpx.h',
		'sigset_t.h', 'aio.h', 'sched_param.h', 'reboot.h', 'ioctls.h', 'route.h', 'epoll.h',
	]
	abi_files = []
	foreach h : abi_headers
		abi_files += 'include/abi-bits/' + h
	endforeach
	install_headers(abi_files, subdir: 'abi-bits', follow_symlinks: true)
	install_headers('include/velos/syscall.h', subdir: 'velos')
	install_headers('include/sys/inotify.h', 'include/sys/xattr.h', 'include/sys/ptrace.h', 'include/sys/sysmacros.h', subdir: 'sys')
endif

if not headers_only
	crt = custom_target('crt1',
		build_by_default: true,
		command: c_compiler.cmd_array() + ['-c', '-o', '@OUTPUT@', '@INPUT@'],
		input: 'crt1.S',
		output: 'crt1.o',
		install: true,
		install_dir: get_option('libdir')
	)
endif
