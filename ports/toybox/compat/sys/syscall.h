// shortcut: toybox makes two system calls by number (renameat2, copy_file_range); VEL OS has neither, so
// both fail with ENOSYS and toybox takes its portable path
#pragma once
#include <errno.h>
#define SYS_renameat2 316
static inline long toybox_no_syscall(void) { errno = ENOSYS; return -1; }
#define syscall(...) toybox_no_syscall()
