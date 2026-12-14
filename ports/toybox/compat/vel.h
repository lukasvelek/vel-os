// included before every toybox source file (-include): what mlibc lacks on VEL OS
#pragma once
#include <termios.h>

static inline int cfsetspeed(struct termios *t, speed_t speed)
{
    return cfsetispeed(t, speed) < 0 ? -1 : cfsetospeed(t, speed);
}

#ifndef TIOCNOTTY
#define TIOCNOTTY 0x5422 // VEL OS's tty has no such ioctl: it fails, which toybox ignores
#endif
#define BLKGETSIZE64 0x80081272 // no block device ioctls on VEL OS: it fails
