// strace (M62): runs a program, or attaches to one, and prints the system calls it makes, with their arguments and
// results. VEL OS's own, not a port of Linux's: the calls and their numbers are VEL OS's (kernel/core/syscall.h)
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#define VELOS_LIBC
#include <velos/syscall.h>
#include "regs.h"

#define TEXT_SHOWN 48 // characters of a string or buffer

// What a call's arguments are: d number, o octal, x hexadecimal, p pointer, s string, b buffer whose length is the next
// argument, r the same but filled by the call (shown with its result), f file descriptor or AT_FDCWD
static const struct { const char *name, *args; } calls[] = {
    [SYS_EXIT] = { "exit", "d" }, [SYS_WRITE] = { "write", "dbd" }, [SYS_NANOSLEEP] = { "nanosleep", "dp" },
    [SYS_READ] = { "read", "drd" }, [SYS_FORK] = { "fork", "" }, [SYS_EXECVE] = { "execve", "spp" },
    [SYS_WAITPID] = { "waitpid", "dpx" }, [SYS_OPEN] = { "open", "sxo" }, [SYS_CLOSE] = { "close", "d" },
    [SYS_PIPE] = { "pipe", "px" }, [SYS_DUP2] = { "dup2", "ddx" }, [SYS_FSTAT] = { "fstat", "dp" },
    [SYS_READDIR] = { "readdir", "dp" }, [SYS_KILL] = { "kill", "dd" }, [SYS_SIGACTION] = { "sigaction", "dpp" },
    [SYS_GETPID] = { "getpid", "" }, [SYS_SETPGID] = { "setpgid", "dd" }, [SYS_GETPGID] = { "getpgid", "d" },
    [SYS_TCSETPGRP] = { "tcsetpgrp", "d" }, [SYS_SIGPROCMASK] = { "sigprocmask", "dpp" }, [SYS_SIGRETURN] = { "sigreturn", "" },
    [SYS_MMAP] = { "mmap", "pxxxdx" }, [SYS_MUNMAP] = { "munmap", "px" }, [SYS_BRK] = { "brk", "p" },
    [SYS_SET_FS_BASE] = { "set_fs_base", "p" }, [SYS_SEEK] = { "seek", "ddd" }, [SYS_STAT] = { "stat", "sp" },
    [SYS_CLOCK_GET] = { "clock_get", "d" }, [SYS_GETPPID] = { "getppid", "" }, [SYS_DUP] = { "dup", "d" },
    [SYS_TCGETPGRP] = { "tcgetpgrp", "" }, [SYS_REBOOT] = { "reboot", "x" }, [SYS_MKDIR] = { "mkdir", "so" },
    [SYS_UNLINK] = { "unlink", "sx" }, [SYS_FTRUNCATE] = { "ftruncate", "dd" }, [SYS_SOCKET] = { "socket", "dxd" },
    [SYS_CONNECT] = { "connect", "dpd" }, [SYS_BIND] = { "bind", "dpd" }, [SYS_LISTEN] = { "listen", "dd" },
    [SYS_ACCEPT] = { "accept", "dpp" }, [SYS_SENDTO] = { "sendto", "dbdxpd" }, [SYS_RECVFROM] = { "recvfrom", "drdxpp" },
    [SYS_SHUTDOWN] = { "shutdown", "dd" }, [SYS_GETSOCKNAME] = { "getsockname", "dpp" }, [SYS_GETPEERNAME] = { "getpeername", "dpp" },
    [SYS_POLL] = { "poll", "pdd" }, [SYS_GETUID] = { "getuid", "" }, [SYS_GETEUID] = { "geteuid", "" },
    [SYS_GETGID] = { "getgid", "" }, [SYS_GETEGID] = { "getegid", "" }, [SYS_SETUID] = { "setuid", "d" },
    [SYS_SETGID] = { "setgid", "d" }, [SYS_CHMOD] = { "chmod", "so" }, [SYS_CHOWN] = { "chown", "sdd" },
    [SYS_UMASK] = { "umask", "o" }, [SYS_TTY_ECHO] = { "tty_echo", "d" }, [SYS_MPROTECT] = { "mprotect", "pxx" },
    [SYS_CHDIR] = { "chdir", "s" }, [SYS_GETCWD] = { "getcwd", "rd" }, [SYS_RENAME] = { "rename", "ss" },
    [SYS_ACCESS] = { "access", "sx" }, [SYS_FCNTL] = { "fcntl", "ddx" }, [SYS_PREAD] = { "pread", "drdd" },
    [SYS_PATHS] = { "paths", "p" },
    [SYS_PATHS_ADD] = { "paths_add", "d" },
    [SYS_CPU_TIME] = { "cpu_time", "d" }, [SYS_PPOLL] = { "ppoll", "pddx" }, [SYS_MSYNC] = { "msync", "px" },
    [SYS_ITIMER] = { "itimer", "pp" }, [SYS_STATFS] = { "statfs", "sdp" },
    [SYS_GROUP] = { "group", "ddpd" }, [SYS_BIND_DIR] = { "bind_dir", "ss" }, [SYS_OVERLAY] = { "overlay", "ssx" },
    [SYS_MOUNT] = { "mount", "ss" }, [SYS_UMOUNT] = { "umount", "s" },
    [SYS_PWRITE] = { "pwrite", "dbdd" }, [SYS_GETRANDOM] = { "getrandom", "pd" }, [SYS_SHM] = { "shm", "d" },
    [SYS_CLONE] = { "clone", "pp" }, [SYS_THREAD_EXIT] = { "thread_exit", "" }, [SYS_FUTEX] = { "futex", "pddd" },
    [SYS_GETTID] = { "gettid", "" }, [SYS_TGKILL] = { "tgkill", "ddd" }, [SYS_SYMLINK] = { "symlink", "ss" },
    [SYS_LINK] = { "link", "ss" }, [SYS_READLINK] = { "readlink", "srd" }, [SYS_LSTAT] = { "lstat", "sp" },
    [SYS_SYNC] = { "sync", "" }, [SYS_PAGE_PHYS] = { "page_phys", "p" }, [SYS_IOCTL] = { "ioctl", "dxp" },
    [SYS_SETSID] = { "setsid", "" }, [SYS_GETSID] = { "getsid", "d" }, [SYS_SOCKETPAIR] = { "socketpair", "dxdp" },
    [SYS_SENDMSG] = { "sendmsg", "dpx" }, [SYS_RECVMSG] = { "recvmsg", "dpx" }, [SYS_CLOCK_SET] = { "clock_set", "dd" },
    [SYS_EPOLL_CREATE] = { "epoll_create", "x" }, [SYS_EPOLL_CTL] = { "epoll_ctl", "dddp" }, [SYS_EPOLL_WAIT] = { "epoll_wait", "dpdd" },
    [SYS_EVENTFD] = { "eventfd", "dx" }, [SYS_SETSOCKOPT] = { "setsockopt", "dddpd" }, [SYS_GETSOCKOPT] = { "getsockopt", "dddpp" },
    [SYS_ACCEPT4] = { "accept4", "dppx" }, [SYS_SETEUID] = { "seteuid", "d" }, [SYS_SETEGID] = { "setegid", "d" },
    [SYS_SETGROUPS] = { "setgroups", "dp" }, [SYS_GETGROUPS] = { "getgroups", "dp" }, [SYS_SHMGET] = { "shmget", "ddx" },
    [SYS_SHMAT] = { "shmat", "dpx" }, [SYS_SHMDT] = { "shmdt", "p" }, [SYS_SHMCTL] = { "shmctl", "ddp" },
    [SYS_NO_NEW_PRIVS] = { "no_new_privs", "" }, [SYS_FILTER] = { "filter", "p" }, [SYS_FDPATH] = { "fdpath", "drd" },
    [SYS_UTIMENS] = { "utimens", "sdd" }, [SYS_INOTIFY_INIT] = { "inotify_init", "x" }, [SYS_INOTIFY_ADD] = { "inotify_add", "dsx" },
    [SYS_INOTIFY_RM] = { "inotify_rm", "dd" }, [SYS_UNSHARE] = { "unshare", "x" }, [SYS_PIVOT_ROOT] = { "pivot_root", "sx" },
    [SYS_LOGIN] = { "login", "ddd" }, [SYS_PTRACE] = { "ptrace", "ddpp" },
    [SYS_SIGALTSTACK] = { "sigaltstack", "pp" }, [SYS_SIGWAIT] = { "sigwait", "xd" },
    [SYS_TIMERFD] = { "timerfd", "dx" }, [SYS_TIMERFD_SET] = { "timerfd_set", "dxpp" }, [SYS_TIMERFD_GET] = { "timerfd_get", "dp" },
    [SYS_FLOCK] = { "flock", "dx" },
    [SYS_MLOCK] = { "mlock", "pxd" },
    [SYS_GETXATTR] = { "getxattr", "sdspxx" }, [SYS_SETXATTR] = { "setxattr", "sdspxx" },
};
#define NCALLS (sizeof(calls) / sizeof(calls[0]))

struct task {
    pid_t tid;
    bool started;   // its first stop (SIGSTOP, ours) has been seen
    bool in_call;
    int shown;      // arguments printed at the call's entry
    struct user_regs_struct entry;
    struct task *next;
};
static struct task *tasks;
static FILE *out;
static bool many;           // more than one task: lines start with the tid
static struct task *open_line; // whose call's line isn't finished yet

static struct task *task_of(pid_t tid)
{
    for (struct task *t = tasks; t != NULL; t = t->next)
        if (t->tid == tid)
            return t;
    struct task *t = calloc(1, sizeof(*t));
    if (t == NULL)
    {
        fprintf(stderr, "strace: out of memory\n");
        exit(1);
    }
    t->tid = tid;
    t->next = tasks;
    many |= tasks != NULL;
    tasks = t;
    return t;
}

static void forget(struct task *t)
{
    struct task **at = &tasks;
    while (*at != t)
        at = &(*at)->next;
    *at = t->next;
    if (open_line == t)
        open_line = NULL;
    free(t);
}

// starts a line about t, after the unfinished one of another task
static void line(struct task *t)
{
    if (open_line != NULL)
        fprintf(out, " <unfinished ...>\n");
    open_line = NULL;
    if (many)
        fprintf(out, "[%d] ", (int)t->tid);
}

// the text at addr of the task, quoted: up to its NUL (len < 0) or len bytes
static void print_text(pid_t tid, unsigned long addr, long len)
{
    char text[TEXT_SHOWN + 1];
    int n = 0;
    bool ended = false, more = false;
    if (addr == 0)
    {
        fprintf(out, "NULL");
        return;
    }
    while (!ended && !more)
    {
        // word by word, each within one page: a string may end just before a page that isn't there
        unsigned long at = addr + (unsigned long)n, base = at & ~7ul;
        if (len >= 0 && n >= len)
            break;
        errno = 0;
        long word = ptrace(PTRACE_PEEKDATA, tid, (void *)base, NULL);
        if (errno != 0)
        {
            if (n == 0)
            {
                fprintf(out, "0x%lx", addr);
                return;
            }
            break;
        }
        for (unsigned i = (unsigned)(at - base); i < 8 && !ended && !more; i++)
        {
            char c = ((char *)&word)[i];
            if (len < 0 ? c == '\0' : n >= len)
                ended = true;
            else if (n == TEXT_SHOWN)
                more = true;
            else
                text[n++] = c;
        }
    }
    fputc('"', out);
    for (int i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n')
            fputs("\\n", out);
        else if (c == '\t')
            fputs("\\t", out);
        else if (c == '"' || c == '\\')
            fprintf(out, "\\%c", c);
        else if (c < 32 || c >= 127)
            fprintf(out, "\\x%02x", c);
        else
            fputc(c, out);
    }
    fprintf(out, more ? "\"..." : "\"");
}

static const char *name_of(long nr)
{
    static char unknown[32];
    if (nr >= 0 && (unsigned long)nr < NCALLS && calls[nr].name != NULL)
        return calls[nr].name;
    snprintf(unknown, sizeof(unknown), "syscall_%ld", nr);
    return unknown;
}

// the arguments from t->shown on; at the entry only those before the first the call fills in
static void print_args(struct task *t, bool entry, long result)
{
    const struct user_regs_struct *r = &t->entry;
    unsigned long a[6] = R_ARGS(r);
    long nr = (long)r->R_NR;
    const char *args = nr >= 0 && (unsigned long)nr < NCALLS && calls[nr].name != NULL ? calls[nr].args : "xxxxxx";
    for (int i = t->shown; args[i] != '\0'; i++)
    {
        if (entry && args[i] == 'r')
            break;
        if (i > 0)
            fputs(", ", out);
        switch (args[i])
        {
            case 'd': fprintf(out, "%ld", (long)a[i]); break;
            case 'o': fprintf(out, "0%lo", a[i]); break;
            case 's': print_text(t->tid, a[i], -1); break;
            case 'b': print_text(t->tid, a[i], (long)a[i + 1]); break;
            case 'r':
                if (result >= 0)
                    print_text(t->tid, a[i], result);
                else
                    fprintf(out, "0x%lx", a[i]);
                break;
            default:
                if (a[i] == 0 && args[i] == 'p')
                    fputs("NULL", out);
                else
                    fprintf(out, "0x%lx", a[i]);
                break;
        }
        t->shown = i + 1;
    }
}

static void on_call(struct task *t)
{
    struct user_regs_struct r;
    if (ptrace(PTRACE_GETREGS, t->tid, NULL, &r) < 0)
        return; // killed meanwhile
    if (!t->in_call)
    {
        t->in_call = true;
        t->entry = r;
        t->shown = 0;
        line(t);
        fprintf(out, "%s(", name_of((long)r.R_NR));
        print_args(t, true, 0);
        open_line = t;
    }
    else
    {
        long result = (long)r.R_RESULT;
        t->in_call = false;
        if (open_line != t)
        {
            line(t);
            fprintf(out, "<... %s resumed>", name_of((long)t->entry.R_NR));
        }
        print_args(t, false, result);
        if (result < 0 && result > -4096)
            fprintf(out, ") = -1 (%s)\n", strerror((int)-result));
        else if (t->entry.R_NR == SYS_MMAP || t->entry.R_NR == SYS_BRK || t->entry.R_NR == SYS_SHMAT)
            fprintf(out, ") = 0x%lx\n", result);
        else
            fprintf(out, ") = %ld\n", result);
        open_line = NULL;
    }
    fflush(out); // a call that hangs is the one to see
}

static int usage(void)
{
    fprintf(stderr, "usage: strace [-f] [-o file] program [argument...]\n"
                    "       strace [-f] [-o file] -p pid\n"
                    "-f: its children and threads too\n");
    return 2;
}

int main(int argc, char **argv)
{
    long attach = 0;
    long options = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXEC;
    int c;
    out = stderr;
    while ((c = getopt(argc, argv, "+fo:p:")) != -1)
        switch (c)
        {
            case 'f': options |= PTRACE_O_TRACEFORK | PTRACE_O_TRACECLONE; break;
            case 'p': attach = strtol(optarg, NULL, 10); break;
            case 'o':
                out = fopen(optarg, "we");
                if (out == NULL)
                {
                    fprintf(stderr, "strace: %s: %s\n", optarg, strerror(errno));
                    return 1;
                }
                break;
            default: return usage();
        }
    if ((attach > 0) == (optind < argc) || attach < 0)
        return usage();

    pid_t first = (pid_t)attach;
    if (attach > 0)
    {
        if (ptrace(PTRACE_ATTACH, first, NULL, NULL) < 0)
        {
            fprintf(stderr, "strace: attach to %ld: %s\n", attach, strerror(errno));
            return 1;
        }
    }
    else
    {
        first = fork();
        if (first < 0)
        {
            perror("strace: fork");
            return 1;
        }
        if (first == 0)
        {
            if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) < 0)
            {
                perror("strace: ptrace");
                _exit(126);
            }
            raise(SIGSTOP); // until strace has set its options
            execvp(argv[optind], argv + optind);
            fprintf(stderr, "strace: %s: %s\n", argv[optind], strerror(errno));
            _exit(127);
        }
        signal(SIGINT, SIG_IGN); // Ctrl-C is for the program (its handlers were set before this)
    }

    // attached to a running program: Ctrl-C ends strace, and the kernel lets go of what it traced
    int code = 0;
    task_of(first);
    while (tasks != NULL)
    {
        int status;
        pid_t tid = waitpid(-1, &status, 0);
        if (tid < 0)
        {
            if (errno == EINTR)
                continue;
            break; // ECHILD: nothing left
        }
        struct task *t = task_of(tid);
        if (WIFEXITED(status) || WIFSIGNALED(status))
        {
            line(t);
            if (WIFEXITED(status))
                fprintf(out, "+++ exited with %d +++\n", WEXITSTATUS(status));
            else
                fprintf(out, "+++ killed: %s +++\n", strsignal(WTERMSIG(status)));
            if (tid == first)
                code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            forget(t);
            continue;
        }
        if (!WIFSTOPPED(status))
            continue;
        int sig = WSTOPSIG(status), pass = 0;
        if (!t->started && sig == SIGSTOP) // ours
        {
            t->started = true;
            ptrace(PTRACE_SETOPTIONS, tid, NULL, (void *)options);
        }
        else if (sig == (SIGTRAP | 0x80))
            on_call(t);
        else if (status >> 16 != 0)
            ; // the new child or thread announces itself; the program after an execve goes on in this line
        else
        {
            pass = sig;
            line(t);
            fprintf(out, "--- %s ---\n", strsignal(sig));
        }
        ptrace(PTRACE_SYSCALL, tid, NULL, (void *)(long)pass);
    }
    fflush(out);
    return code;
}
