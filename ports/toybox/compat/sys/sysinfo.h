// sysinfo is not on VEL OS; the commands that use it (free, uptime, sysinfo) are not built
#pragma once
#include <errno.h>
struct sysinfo { long uptime; unsigned long loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
                 unsigned short procs; unsigned long totalhigh, freehigh; unsigned int mem_unit; };
static inline int sysinfo(struct sysinfo *i) { (void)i; errno = ENOSYS; return -1; }
