// inotify until VEL OS has one (DESIGN.md, M50a): every call fails with ENOSYS, so tail -f polls
#pragma once
#include <errno.h>
#include <stdint.h>
#define IN_MODIFY 0x2
#define IN_ATTRIB 0x4
#define IN_CLOSE_WRITE 0x8
#define IN_MOVE_SELF 0x800
#define IN_DELETE_SELF 0x400
struct inotify_event { int wd; uint32_t mask, cookie, len; char name[]; };
static inline int inotify_init(void) { errno = ENOSYS; return -1; }
static inline int inotify_add_watch(int fd, const char *path, uint32_t mask) { (void)fd, (void)path, (void)mask; errno = ENOSYS; return -1; }
