#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/idt.h"
#include "core/sched.h"

#define ARGS_MAX       32   // most arguments a program can be started with
#define ARGS_MAX_BYTES 2048 // their total size, NULs included (they must fit in one stack page)
#define FD_MAX         32

struct file;

struct process {
    int64_t pid;
    int64_t pgid;               // process group, for Ctrl-C and kill(-pgid)
    char name[64];              // the thread's name points here
    // guarded by process_lock:
    struct process *parent;     // NULL for processes the kernel started (init)
    struct process *children;   // linked through sibling
    struct process *sibling;
    struct process *next;       // in the list of all processes
    struct thread *thread;      // NULL until it first runs
    bool zombie;                // exited, waiting for its parent to collect status
    int status;                 // wait status (W_EXITCODE / W_SIGNALED), once a zombie
    struct waitq child_exited;  // the process sleeps here in waitpid
    // written by any cpu with __atomic:
    uint64_t pending;           // bit n: signal n was sent and not dealt with yet
    // only touched by the process's own thread:
    uint64_t ignored;           // bit n: signal n is set to SIG_IGN
    struct file *fds[FD_MAX];
    struct interrupt_frame *start_frame; // registers it starts with, until it first runs
};

// Starts the ELF executable at path as a process with no parent, reading and writing the
// console on fds 0-2. For init. Returns its pid or -errno.
int64_t process_spawn(const char *path, char *const argv[]);
// For the kernel: waits for a process started by process_spawn and returns its wait status.
int process_wait(int64_t pid);

// The system calls. f is the caller's saved user registers.
int64_t process_fork(struct interrupt_frame *f);
int64_t process_execve(struct interrupt_frame *f, const char *path, char *const argv[]);
int64_t process_waitpid(int64_t pid, int *status, int options);
__attribute__((noreturn)) void process_exit(int status); // status: W_EXITCODE or W_SIGNALED
int64_t process_kill(int64_t pid, int sig);
int64_t process_kill_group(int64_t pgid, int sig);
int64_t process_signal(int sig, uint64_t setting);
int64_t process_setpgid(int64_t pid, int64_t pgid);
int64_t process_getpgid(int64_t pid);

// True if the current process has a signal that will end it: blocking calls return -EINTR.
bool signal_pending(void);
// Acts on pending signals before returning to user mode: exits if one is fatal.
void signal_deliver(void);
