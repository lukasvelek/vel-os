#pragma once
// The system call ABI, shared with user space (user/lib). Number in rax, arguments in
// rdi, rsi, rdx, r10; result in rax, -1 on error.
// shortcut: path-based file calls and spawn/wait stand in for fds, fork and execve until M11

#define SYS_EXIT      0 // exit(code)
#define SYS_WRITE     1 // write(buf, len) -> len; prints to the console
#define SYS_SLEEP_MS  2 // sleep_ms(ms)
#define SYS_READ      3 // read(buf, len) -> count; waits for keyboard input, returns at least 1 character
#define SYS_SPAWN     4 // spawn(path, argv) -> pid; argv is NULL-terminated
#define SYS_WAIT      5 // wait(pid) -> exit code of pid (-1 if it was killed)
#define SYS_READDIR   6 // readdir(path, index, struct sys_dirent *) -> 0, -1 past the last entry
#define SYS_READ_FILE 7 // read_file(path, offset, buf, len) -> bytes read, 0 at the end

#ifndef __ASSEMBLER__
#include <stdint.h>

#define SYS_DIRENT_FILE 1
#define SYS_DIRENT_DIR  2

struct sys_dirent {
    char name[256];
    uint32_t type; // SYS_DIRENT_FILE or SYS_DIRENT_DIR
};

void syscall_init(void); // kernel only
#endif
