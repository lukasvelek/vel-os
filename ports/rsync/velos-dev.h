// mlibc here has no <sys/sysmacros.h>; rsync wants major, minor and makedev
#include <bits/sysmacros.h>
#define major(d) __mlibc_dev_major(d)
#define minor(d) __mlibc_dev_minor(d)
#define makedev(a, b) __mlibc_dev_makedev(a, b)
