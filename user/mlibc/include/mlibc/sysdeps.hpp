#pragma once

#include <mlibc/sysdep-signatures.hpp>

namespace mlibc {

// The system calls VEL OS implements (sysdeps.cpp). mlibc reports ENOSYS for the others.
struct VelosSysdepTags :
	LibcLog,
	LibcPanic,
	Exit,
	TcbSet,
	FutexWait,
	FutexWake,
	AnonAllocate,
	AnonFree,
	VmMap,
	VmUnmap,
	VmProtect,
	Open,
	Mkdir,
	Rmdir,
	Unlinkat,
	Ftruncate,
	Fsync,
	OpenDir,
	ReadEntries,
	Read,
	Write,
	Seek,
	Close,
	Stat,
	Isatty,
	Ioctl,
	Pipe,
	Dup,
	Dup2,
	Fcntl,
	Readv,
	Writev,
	Pread,
	Pwrite,
	GetEntropy,
	Chdir,
	Rename,
	Renameat,
	Access,
	Faccessat,
	Openat,
	Readlink,
	Uname,
	GetHostname,
	GetRlimit,
	ClockGet,
	Sleep,
	GetCwd,
	Fork,
	Execve,
	Waitpid,
	Kill,
	Sigaction,
	Sigprocmask,
	GetPid,
	GetPpid,
	GetPgid,
	SetPgid,
	GetUid,
	GetEuid,
	GetGid,
	GetEgid,
	SetUid,
	SetGid,
	Chmod,
	Fchownat,
	Umask,
	Tcgetattr,
	Tcsetattr,
	Reboot,
	Socket,
	Connect,
	Bind,
	Listen,
	Accept,
	Sendto,
	Recvfrom,
	Shutdown,
	Sockname,
	Peername,
	Poll
{};

template<typename Tag>
using Sysdeps = SysdepOf<VelosSysdepTags, Tag>;

struct SysdepTraits {
	static constexpr bool usesRtNetlink = false;
};

} // namespace mlibc
