#pragma once
#include <errno.h>
#include <sys/socket.h>
// shortcut: no list of addresses, so Foundation's Host has none; write it when the kernel answers SIOCGIFCONF
struct ifaddrs { struct ifaddrs *ifa_next; char *ifa_name; unsigned ifa_flags; struct sockaddr *ifa_addr, *ifa_netmask, *ifa_dstaddr; void *ifa_data; };
static inline int getifaddrs(struct ifaddrs **list) { *list = 0; errno = ENOSYS; return -1; }
static inline void freeifaddrs(struct ifaddrs *list) { (void)list; }
