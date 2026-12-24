#pragma once
#include "fs/vfs.h"

// /proc (M26f): read-only text made when it is read. /proc/<pid>/status for each process
// (Linux's "Name:", "State:", "Pid:", "PPid:", "Uid:" ... lines; /proc/self is the caller's), /proc/meminfo, /proc/mounts and
// /proc/net/resolv.conf (the DNS servers DHCP gave; /etc/resolv.conf links to it) and /proc/cmdline (the
// kernel command line: init looks for "text", M27).
const char *kernel_cmdline(void); // kernel.c
bool cmdline_has(const char *word); // kernel.c: is it on the command line?
struct vnode *procfs_init(void);
