// LLVM asks for the terminal's width with TIOCGWINSZ, which mlibc's sys/ioctl.h has only with its
// Linux option: struct winsize and Linux's number. VEL OS refuses it, so LLVM assumes 80 columns.
#include_next <sys/ioctl.h>
#include <bits/winsize.h>
#define TIOCGWINSZ 0x5413
