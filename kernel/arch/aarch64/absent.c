#include "core/syscall_impl.h"

// 32-bit programs are x86's only (linux32.c)
int64_t syscall_linux32(struct interrupt_frame *f) { (void)f; return -ENOSYS; }
bool linux32_restartable(uint64_t nr) { (void)nr; return false; }
