// major, minor and makedev (M59a): glibc's split of a dev_t. mlibc's copy comes with its whole Linux option, off here
#ifndef _SYS_SYSMACROS_H
#define _SYS_SYSMACROS_H

#define major(dev) ((unsigned int)((((unsigned long long)(dev) >> 8) & 0xfffu) | (((unsigned long long)(dev) >> 32) & ~0xfffu)))
#define minor(dev) ((unsigned int)(((unsigned long long)(dev) & 0xffu) | (((unsigned long long)(dev) >> 12) & ~0xffu)))
#define makedev(major, minor) ((((major) & 0xfffull) << 8) | (((major) & ~0xfffull) << 32) | ((minor) & 0xffull) | (((minor) & ~0xffull) << 12))

#endif
