#pragma once
#include "fs/vfs.h"

// /proc (M26f): read-only text made when it is read. /proc/<pid>/status for each process
// (Linux's "Name:", "State:", "Pid:", "PPid:", "Uid:" ... lines; /proc/self is the caller's), /proc/meminfo, /proc/mounts and
// /proc/net/resolv.conf (the DNS servers DHCP gave; /etc/resolv.conf links to it).
struct vnode *procfs_init(void);
