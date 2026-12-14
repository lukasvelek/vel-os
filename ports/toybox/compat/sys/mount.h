// toybox includes <sys/mount.h> everywhere; VEL OS mounts only at boot, so it has no mount()
// (the commands that need it, mount and umount, are not built)
#pragma once
#define MS_RDONLY 1
#define MS_NOSUID 2
#define MS_NODEV  4
#define MS_NOEXEC 8
#define MNT_FORCE 1
#define MNT_DETACH 2

// statfs as on Linux, from statvfs (df and stat -f)
#include <sys/statvfs.h>
struct statfs {
    long f_type, f_bsize, f_frsize, f_flags, f_namelen;
    unsigned long f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    struct { int __val[2]; } f_fsid;
};
static inline int toybox_statfs_from(int r, struct statvfs *v, struct statfs *s)
{
    if (r == 0)
        *s = (struct statfs){ .f_bsize = (long)v->f_bsize, .f_frsize = (long)v->f_frsize, .f_flags = (long)v->f_flag,
                              .f_namelen = (long)v->f_namemax, .f_blocks = v->f_blocks, .f_bfree = v->f_bfree,
                              .f_bavail = v->f_bavail, .f_files = v->f_files, .f_ffree = v->f_ffree };
    return r;
}
static inline int statfs(const char *path, struct statfs *s)
{
    struct statvfs v;
    return toybox_statfs_from(statvfs(path, &v), &v, s);
}
static inline int fstatfs(int fd, struct statfs *s)
{
    struct statvfs v;
    return toybox_statfs_from(fstatvfs(fd, &v), &v, s);
}
