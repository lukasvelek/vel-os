#pragma once
// VEL OS has no signalfd: DISPATCH_SOURCE_TYPE_SIGNAL sources never fire
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <fcntl.h>
#define SFD_NONBLOCK O_NONBLOCK
#define SFD_CLOEXEC O_CLOEXEC
struct signalfd_siginfo { uint32_t ssi_signo; uint8_t rest[124]; };
static inline int signalfd(int fd, const sigset_t *set, int flags) { (void)fd; (void)set; (void)flags; errno = ENOSYS; return -1; }
