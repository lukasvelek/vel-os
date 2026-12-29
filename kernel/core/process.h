#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "arch/trap.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "fs/vfs.h"
#include "mm/uspace.h"

#define ARGS_MAX       16384       // most arguments (and, separately, environment strings) a program can start with
#define ARGS_MAX_BYTES (256 * 1024) // their total size, NULs included
#define USER_PROCESSES 200         // a user's RLIMIT_NPROC unless root raised it: leaves root some of PROCESS_MAX
#define FD_MAX         65536       // the most one process may have, if root allows it; the limit starts at 1024

struct file;
struct fpu_state;

// Who a process acts as: the real ids (who started it), the effective ones (what it may do) and
// the saved ones (what a setuid program may switch back to). User 0 is root, who may do anything.
struct cred {
    uint32_t ruid, euid, suid;
    uint32_t rgid, egid, sgid;
    uint32_t ngroups;           // supplementary groups (setgroups), checked with egid for file access
    uint32_t groups[SYS_NGROUPS];
};

struct process {
    int64_t pid;
    int64_t pgid;               // process group, for Ctrl-C and kill(-pgid)
    int64_t sid;                // session (M26d): the pid of the setsid() caller that began it
    struct tty *ctty;           // controlling terminal (a reference), or NULL; changed by its own threads
    char name[64];              // the thread's name points here
    // guarded by process_lock:
    struct process *parent;     // NULL for processes the kernel started (init)
    struct process *children;   // linked through sibling
    struct process *sibling;
    struct process *next;       // in the list of all processes
    struct thread *threads;     // its running threads, linked through thread_user.next (M26b)
    uint32_t nthreads;          // threads created and not gone yet (also read with __atomic, vmm.c)
    struct thread *zapper;      // the thread ending the others (exit or execve), or NULL
    struct waitq threads_left;  // the zapper sleeps here until it is the only thread
    bool zombie;                // exited, waiting for its parent to collect status
    struct sys_siginfo child_info; // the last child that ended, for SIGCHLD handlers
    struct ptimer *timers;      // that send it signals (process.c); not inherited
    int status;                 // wait status (W_EXITCODE / W_SIGNALED), once a zombie
    struct waitq child_exited;  // the process sleeps here in waitpid (also woken when a child stops or continues)
    bool stopped;               // job control: stopped by SIGSTOP/SIGTSTP/SIGTTIN/SIGTTOU until SIGCONT
    int report;                 // a stop (W_STOPCODE) or continue (W_CONTINUED) not yet seen by waitpid, or 0
    struct waitq continued;     // its threads sleep here while it is stopped
    // written by any cpu with __atomic:
    bool signalfds;             // it has made a signalfd (M50a): a blocked signal is news to poll
    uint64_t pending;           // bit n: signal n was sent to the process and no thread took it yet
    // shortcut: only touched by the process's threads, which don't lock them against each other
    // (actions, cwd, cred); give them a lock when programs share fds across threads heavily
    struct sys_sigaction actions[NSIG];
    uint64_t cpu_ns, child_ns;  // time on a cpu: its threads', and that of the children it waited for (with theirs)
    uint64_t start_blocked;     // the signal mask its first thread starts with (fork)
    struct uspace mem;
    spinlock_t fd_lock;         // guards fds: a thread's close or dup2 while another uses the file (M30a)
    struct file **fds;          // fd_cap of them, a multiple of 64 (process_fds_grow)
    uint64_t *cloexec;          // bit n % 64 of word n / 64: fd n closes at execve
    int64_t fd_cap, fd_free;    // no fd below fd_free is free
#define CLOEXEC_GET(p, fd) (((p)->cloexec[(fd) / 64] >> ((fd) % 64)) & 1)
#define CLOEXEC_SET(p, fd, on) ((p)->cloexec[(fd) / 64] = ((p)->cloexec[(fd) / 64] & ~(1ULL << ((fd) % 64))) | ((uint64_t)(on) << ((fd) % 64)))
    uint64_t nofile[2], nproc[2], memlock[2], core[2]; // soft and hard limits (SYS_RLIMIT), inherited; RLIMIT_AS is mem.max
    char cwd[VFS_PATH_MAX];     // the working directory, canonical (vfs_abspath)
    // changed only by the process's own thread; read by others under process_lock (kill)
    struct cred cred;
    uint32_t umask;             // permission bits open and mkdir leave out
    struct sysfilter *filter;   // the system call filters (M38a), newest first; NULL: none
    bool no_new_privs;          // execve ignores setuid and setgid bits
    // namespaces (M38b), inherited by children
    uint32_t pidns;             // 0: the first one, which sees every process; others see only their own
    // Linux's clone(CLONE_NEWPID) also counts from 1: pids and tids are the kernel's less this, for its Linux programs
    // (linux.c translates). 0 in the first namespace and in one from SYS_UNSHARE, whose programs see the kernel's
    int64_t pid_base;
    uint32_t login;             // M55a: its login session (0: none), inherited; only root changes it
    bool no_net;                // SYS_CLONE_NEWNET: no AF_INET sockets
    bool own_root;              // SYS_CLONE_NEWNS: pivot_root is allowed
    bool root_rdonly;           // nothing under root may be changed
    struct pathrules *paths;    // M54c: the directories closed to it, or NULL
    struct group *group;        // M60a: its resource group (a reference), or NULL; changed by its own only thread
    uint32_t dirs_shared;       // CLONE_FS: the processes with this number change root and cwd together; 0: its own
    struct dirs *new_dirs;      // what another of them set, which its next system call takes over (process_take_dirs), or NULL
    char root[VFS_PATH_MAX];    // "" or the canonical directory that is "/" for it; cwd is inside it, written without it
    struct interrupt_frame *start_frame; // registers it starts with, until it first runs
    struct fpu_state *start_fpu; // registers it starts with (fork); NULL: the defaults
    uint64_t start_fs_base;
    struct thread_segs start_segs;
    struct vfork *vfork;         // the vfork caller waiting for it (process.c), or NULL
    uint64_t start_set_tid;      // process_fork's set_tid
    // ptrace and /proc/PID/mem (M62), guarded by process_lock:
    uint64_t pml4;               // its address space, for process_visit
    uint32_t visitors;           // others using its memory: it neither exits nor replaces its program meanwhile
    uint32_t execs;              // threads in execve: nobody new may trace it or visit its memory
    bool secure;                 // runs or ran with other ids than its user's (setuid): only root may trace it
    struct trace_exit *trace_exits; // threads it traced that ended, for its waitpid
    struct process *exit_tracer; // a zombie whose tracer (not its parent) must see its status first
    int64_t start_tracer;        // pid of the process that traces its first thread from the start, or 0
    uint32_t start_trace_opts;
    bool start_seized, *joined;  // *joined: set once its first thread is there (process_fork waits for it when traced)
};

// Starts the ELF executable at path as a process with no parent, reading and writing the
// console on fds 0-2, as root. For init. Returns its pid or -errno.
int64_t process_spawn(const char *path, char *const argv[]);
// For the kernel: waits for a process started by process_spawn and returns its wait status.
int process_wait(int64_t pid);

// The system calls. f is the caller's saved user registers.
// flags, Linux's clone's: the child shares root and cwd; the call returns only when the child has run execve or ended; the
// child is the first of a new pid namespace, and the others in it die with it; it has no network. The caller checked who may
#define FORK_FS     0x00000200
#define FORK_VFORK  0x00004000
#define FORK_NEWPID SYS_CLONE_NEWPID
#define FORK_NEWNET SYS_CLONE_NEWNET
// stack: where the child's starts (0: where the caller's is); set_tid: a word of the child's memory that gets its pid, or 0
int64_t process_fork(struct interrupt_frame *f, uint64_t stack, uint64_t set_tid, uint64_t flags);
int64_t process_number(int64_t pid); // the pid the caller knows process pid by; 0: it can't see it
void process_set_dirs(const char *root, const char *cwd); // the caller's root (NULL: stays) and working directory, and of those it shares them with
void process_take_dirs(void);
int64_t process_execve(struct interrupt_frame *f, const char *path, char *const argv[], char *const envp[]);
int64_t process_waitpid(int64_t pid, int *status, int options);
__attribute__((noreturn)) void process_exit(int status); // status: W_EXITCODE or W_SIGNALED; ends all threads
// the system call filters (M38a, syscall.c): one more user of s (returned), or one fewer
struct sysfilter *sysfilter_ref(struct sysfilter *s);
bool sysfilter_is_linux(const struct sysfilter *s); // seccomp's
void sysfilter_put(struct sysfilter *s);
// clone (M26b): a new thread of the current process, starting in user mode with f's registers but
// rax 0, rsp stack and fs base tls. Returns its tid or -errno. set_tid (or 0) gets the tid before it runs; clear_tid: thread_user's
// segs: a 32-bit program's, where its tls is; NULL: the caller's
int64_t process_clone(struct interrupt_frame *f, uint64_t stack, uint64_t tls, uint64_t set_tid, uint64_t clear_tid, const struct thread_segs *segs);
__attribute__((noreturn)) void process_thread_exit(int status); // the last thread's exit ends the process with status
int64_t process_gettid(void);
int64_t process_sigwait(uint64_t set, uint64_t ns); // SYS_SIGWAIT
int64_t process_tgkill(int64_t pid, int64_t tid, int sig);
// Timers that send the current process a signal (Linux's setitimer and timer_create, M50c). Times are timer_ns.
#define PTIMER_ITIMER 0 // setitimer's, always there; the others' ids come from process_timer_new
int64_t process_timer_new(int sig, bool tag);   // its id, whose bit 0 is tag
int64_t process_timer_set(int64_t id, uint64_t at, uint64_t interval);               // at 0: off
int64_t process_timer_get(int64_t id, uint64_t *left, uint64_t *interval); // left 0: off
int64_t process_timer_delete(int64_t id);
int64_t process_kill(int64_t pid, int sig); // only processes the caller may signal (same user, or root)
int64_t process_kill_group(int64_t pgid, int sig); // for the kernel (Ctrl-C): no permission check
int64_t process_sigaction(int sig, const struct sys_sigaction *act, struct sys_sigaction *old);
int64_t process_sigprocmask(int how, const uint64_t *set, uint64_t *old);
void process_sigreturn(struct interrupt_frame *f);
void process_sigreturn32(struct interrupt_frame *f, bool rt); // a 32-bit program's; rt: from a handler with SA_SIGINFO
void process_mask_call(uint64_t mask); // blocked signals until the current call ends (ppoll, sigsuspend)
void process_mask_restore(void);
int64_t process_getppid(void);
int64_t process_setsid(void);
// /proc (M26f): what ps shows of a process, copied out from under the process lock
struct process_info {
    int64_t pid, ppid, pgid, sid;
    uint32_t uid, nthreads, login, confined; // confined: SYS_PATHS closed something to it (M54c)
    char state;   // 'R' alive (running or sleeping: not told apart), 'T' stopped, 'Z' a zombie
    char name[64];
    uint64_t cpu_ns, resident; // time on a cpu; pages mapped, about
};

int64_t process_cpu_time(int64_t who); // SYS_CPU_TIME
struct interrupt_frame;
bool process_core_dump(const struct interrupt_frame *f, int sig); // coredump.c: the caller is dying of sig; true: written
#define PROCESS_INFO_MAX 256 // PROCESS_MAX: room for every process
int64_t process_rlimit(int resource, const uint64_t set[2], uint64_t old[2]); // SYS_RLIMIT
int process_unshare(uint64_t flags); // SYS_UNSHARE
// M65, for the reclaim thread: the living process with the next higher pid than *after, which it then holds, or NULL. It
// can't end or run another program until process_leave
struct process *process_next(int64_t *after);
void process_leave(struct process *p);
uint64_t process_address_space(struct process *p);
struct vmm_pin;
int process_pins(struct process *p, struct vmm_pin *out, int max); // its threads' pins; -1: too many, leave it alone
int64_t process_login(uint64_t op, uint64_t id, uint64_t sig); // SYS_LOGIN
int process_snapshot(struct process_info *out, int max); // how many it filled
int64_t process_auxv(int64_t pid, void *buf, uint64_t len); // the auxiliary vector it was started with: bytes
int64_t process_exe(int64_t pid, char *buf, uint64_t size); // its program's path, not ended by a 0: the length
int64_t process_cwd(int64_t pid, char *buf, uint64_t size); // its working directory, the same
int64_t process_thread_owner(int64_t tid, bool *asleep); // the pid of the process thread tid is of, or -1; asleep: or NULL
int64_t process_thread_at(int64_t pid, uint64_t index); // the tid of its index-th thread, or -1
int64_t process_getsid(int64_t pid);
// controlling terminals (M26d), for tty.c: the caller's
struct tty;
bool process_has_ctty(struct tty *t);                 // t is the caller's session's terminal
int process_acquire_ctty(struct tty *t, bool steal);  // TIOCSCTTY; steal: from another session (root)
int process_drop_ctty(struct tty *t);                 // TIOCNOTTY
struct tty *process_ctty(void);                       // with a reference, or NULL (/dev/tty)
// job control: if the caller is in a background group of its controlling terminal t, sends sig
// (SIGTTIN) to its group and returns -EINTR, or -EIO if it ignores or blocks sig; 0 otherwise
int process_tty_background(struct tty *t, int sig);
int64_t process_setpgid(int64_t pid, int64_t pgid);
int64_t process_getpgid(int64_t pid);
int64_t process_setuid(uint64_t uid);
int64_t process_setgid(uint64_t gid);
int64_t process_seteuid(uint64_t uid);
int64_t process_setegid(uint64_t gid);
int64_t process_setgroups(uint64_t n, const uint32_t *groups); // groups: a kernel copy
// out of memory: SIGKILL to the biggest process; true if that is the caller
bool process_oom_kill(void);
bool cred_in_group(const struct cred *c, uint32_t gid);        // a supplementary group of c

// The current process's ids; the kernel's own threads act as root.
const struct cred *current_cred(void);

// True if the current process has a signal to act on (end it or run a handler):
// blocking calls then return -EINTR.
uint64_t process_pending(void); // bit n: signal n waits for the calling thread, blocked or not
bool process_dying(void); // the current thread is about to end, by a signal or another thread's exit
bool signal_pending(void);
// Acts on pending signals before returning to user mode (f): exits if one is fatal, or
// changes f to run its handler.
void signal_deliver(struct interrupt_frame *f);
// The kernel log gets the calls that led to f, from the user's frame pointers: "[pid P #N path+0xoffset]"
void process_backtrace(const struct interrupt_frame *f);
// A fault in user mode (f): runs the process's handler for sig with si_addr addr (or its tracer decides) and returns
// true; false if sig has no handler or is blocked (the caller kills the process).
// The current process touched addr: 0 once the page is there, else the signal that access ends in (SIGKILL: out of memory), and
// in *code its si_code
int process_page_fault(uint64_t addr, bool write, bool exec, int *code);
bool signal_fault(struct interrupt_frame *f, int sig, int code, uint64_t addr); // code: si_code

// ptrace (M62)
int64_t process_ptrace(int64_t request, int64_t tid, uint64_t addr, uint64_t data);
void process_trace_syscall(struct interrupt_frame *f); // at a system call's entry and exit, if the tracer asked for it
// The memory of process pid, if the caller may trace it: copies between it and a kernel buffer. -> bytes or -errno
int64_t process_memory(int64_t pid, uint64_t addr, void *buf, uint64_t len, bool write);
int64_t process_format_maps(int64_t pid, char *buf, size_t size); // /proc/PID/maps: the length it needs, or -errno
void process_fds_grow(struct process *p, int64_t fd); // room for fd (< FD_MAX) in p's table; fd_lock not held
