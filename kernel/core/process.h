#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/idt.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "fs/vfs.h"
#include "mm/uspace.h"

#define ARGS_MAX       16384       // most arguments (and, separately, environment strings) a program can start with
#define ARGS_MAX_BYTES (256 * 1024) // their total size, NULs included
#define FD_MAX         64          // a bit each in cloexec

struct file;
struct fpu_state;

// Who a process acts as: the real ids (who started it), the effective ones (what it may do) and
// the saved ones (what a setuid program may switch back to). User 0 is root, who may do anything.
struct cred {
    uint32_t ruid, euid, suid;
    uint32_t rgid, egid, sgid;
};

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
    struct sys_sigaction actions[NSIG];
    uint64_t blocked;           // bit n: signal n waits in pending until unblocked
    struct uspace mem;
    struct file *fds[FD_MAX];
    uint64_t cloexec;           // bit n: fd n closes at execve
    char cwd[VFS_PATH_MAX];     // the working directory, canonical (vfs_abspath)
    // changed only by the process's own thread; read by others under process_lock (kill)
    struct cred cred;
    uint32_t umask;             // permission bits open and mkdir leave out
    struct interrupt_frame *start_frame; // registers it starts with, until it first runs
    struct fpu_state *start_fpu; // registers it starts with (fork); NULL: the defaults
    uint64_t start_fs_base;
};

// Starts the ELF executable at path as a process with no parent, reading and writing the
// console on fds 0-2, as root. For init. Returns its pid or -errno.
int64_t process_spawn(const char *path, char *const argv[]);
// For the kernel: waits for a process started by process_spawn and returns its wait status.
int process_wait(int64_t pid);

// The system calls. f is the caller's saved user registers.
int64_t process_fork(struct interrupt_frame *f);
int64_t process_execve(struct interrupt_frame *f, const char *path, char *const argv[], char *const envp[]);
int64_t process_waitpid(int64_t pid, int *status, int options);
__attribute__((noreturn)) void process_exit(int status); // status: W_EXITCODE or W_SIGNALED
int64_t process_kill(int64_t pid, int sig); // only processes the caller may signal (same user, or root)
int64_t process_kill_group(int64_t pgid, int sig); // for the kernel (Ctrl-C): no permission check
int64_t process_sigaction(int sig, const struct sys_sigaction *act, struct sys_sigaction *old);
int64_t process_sigprocmask(int how, const uint64_t *set, uint64_t *old);
void process_sigreturn(struct interrupt_frame *f);
int64_t process_getppid(void);
int64_t process_setpgid(int64_t pid, int64_t pgid);
int64_t process_getpgid(int64_t pid);
int64_t process_setuid(uint64_t uid);
int64_t process_setgid(uint64_t gid);

// The current process's ids; the kernel's own threads act as root.
const struct cred *current_cred(void);

// True if the current process has a signal to act on (end it or run a handler):
// blocking calls then return -EINTR.
bool signal_pending(void);
// Acts on pending signals before returning to user mode (f): exits if one is fatal, or
// changes f to run its handler.
void signal_deliver(struct interrupt_frame *f);
