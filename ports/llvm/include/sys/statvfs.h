// LLVM on a unix it doesn't know reads BSD's names: f_flags and MNT_LOCAL. VEL OS has no statvfs
// yet (it fails, so LLVM never gets to the flag); the value is BSD's.
#include_next <sys/statvfs.h>
#define f_flags f_flag
#define MNT_LOCAL 0x1000
