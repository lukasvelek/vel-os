// statfs as on Linux, from statvfs: libuv's uv_fs_statfs wants it (as in the toybox port's compat/)
#pragma once
#include <sys/statvfs.h>
struct statfs {
    long f_type, f_bsize, f_frsize, f_flags, f_namelen;
    unsigned long f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    struct { int __val[2]; } f_fsid;
    long f_spare[4];
};
static inline int statfs(const char *path, struct statfs *s)
{
    struct statvfs v;
    if (statvfs(path, &v) < 0)
        return -1;
    *s = (struct statfs){ .f_bsize = (long)v.f_bsize, .f_frsize = (long)v.f_frsize, .f_flags = (long)v.f_flag,
                          .f_namelen = (long)v.f_namemax, .f_blocks = v.f_blocks, .f_bfree = v.f_bfree,
                          .f_bavail = v.f_bavail, .f_files = v.f_files, .f_ffree = v.f_ffree };
    return 0;
}
