#include <stdint.h>
#include "core/syscall.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "drivers/timer.h"
#include "drivers/tty.h"
#include "fs/file.h"
#include "fs/pipe.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define PATH_MAX 256

_Static_assert(SYS_STAT_FILE == VFS_FILE && SYS_STAT_DIR == VFS_DIR, "dirent types are passed through");
_Static_assert(sizeof(((struct sys_dirent *)0)->name) == VFS_NAME_MAX + 1, "dirent names are passed through");

#define MSR_EFER    0xC0000080
#define MSR_STAR    0xC0000081
#define MSR_LSTAR   0xC0000082
#define MSR_SFMASK  0xC0000084

void syscall_entry(void); // usermode.S

void syscall_init(void)
{
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1); // sce: enable syscall/sysret
    // syscall loads cs = 0x08, ss = 0x10. We return with iretq, so the sysret half
    // (user selectors) is only filled in for completeness.
    wrmsr(MSR_STAR, ((uint64_t)(GDT_USER_DATA - 8) << 48) | ((uint64_t)GDT_KERNEL_CODE << 32));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_SFMASK, 0x700); // clear tf, if and df on entry
}

// ---- user memory ----

// Copies a NUL-terminated user string into dst (size bytes): 0, or -EFAULT / -E2BIG.
static int64_t copy_string_from_user(char *dst, uint64_t src, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        if ((i == 0 || (src + i) % PAGE_SIZE == 0) && !vmm_user_readable(src + i, 1))
            return -EFAULT;

        dst[i] = ((const char *)src)[i];
        if (dst[i] == '\0')
            return 0;
    }

    return -E2BIG;
}

// Copies a user argv array (NULL-terminated pointers to strings) into argv, with the
// strings in strings (ARGS_MAX_BYTES).
static int64_t copy_argv_from_user(char *argv[ARGS_MAX + 1], char *strings, uint64_t user_argv)
{
    size_t used = 0, argc = 0;

    for (;; argc++)
    {
        uint64_t slot = user_argv + argc * sizeof(uint64_t);
        if (slot < user_argv || !vmm_user_readable(slot, sizeof(uint64_t)))
            return -EFAULT;

        uint64_t arg = *(const uint64_t *)slot;
        if (arg == 0)
            break;
        if (argc == ARGS_MAX)
            return -E2BIG;

        int64_t err = copy_string_from_user(strings + used, arg, ARGS_MAX_BYTES - used);
        if (err < 0)
            return err;

        argv[argc] = strings + used;
        used += strlen(argv[argc]) + 1;
    }

    argv[argc] = NULL;
    return 0;
}

// ---- file descriptors ----

static struct file *fd_get(int64_t fd)
{
    if (fd < 0 || fd >= FD_MAX)
        return NULL;
    return thread_current_process()->fds[fd];
}

// lowest free fd for f, which it takes over; -EMFILE (and f closed) if there is none
static int64_t fd_install(struct file *f)
{
    struct file **fds = thread_current_process()->fds;

    for (int64_t fd = 0; fd < FD_MAX; fd++)
    {
        if (fds[fd] == NULL)
        {
            fds[fd] = f;
            return fd;
        }
    }

    file_unref(f);
    return -EMFILE;
}

static int64_t sys_read(int64_t fd, uint64_t buf, uint64_t len)
{
    struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (!vmm_user_writable(buf, len))
        return -EFAULT;
    return f->ops->read(f, (void *)buf, len);
}

static int64_t sys_write(int64_t fd, uint64_t buf, uint64_t len)
{
    struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (!vmm_user_readable(buf, len))
        return -EFAULT;
    return f->ops->write(f, (const void *)buf, len);
}

static int64_t sys_open(uint64_t user_path, uint64_t flags)
{
    char path[PATH_MAX];
    int64_t err = copy_string_from_user(path, user_path, sizeof(path));
    if (err < 0)
        return err;
    if (flags != O_RDONLY)
        return -EROFS; // the vfs is read-only for now

    struct file *f = file_open(path, &err);
    return f != NULL ? fd_install(f) : err;
}

static int64_t sys_close(int64_t fd)
{
    struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;

    thread_current_process()->fds[fd] = NULL;
    file_unref(f);
    return 0;
}

static int64_t sys_pipe(uint64_t user_fds)
{
    if (!vmm_user_writable(user_fds, 2 * sizeof(int)))
        return -EFAULT;

    struct file *r, *w;
    pipe_create(&r, &w);

    int64_t rfd = fd_install(r);
    if (rfd < 0)
    {
        file_unref(w);
        return rfd;
    }
    int64_t wfd = fd_install(w);
    if (wfd < 0)
    {
        sys_close(rfd);
        return wfd;
    }

    ((int *)user_fds)[0] = (int)rfd;
    ((int *)user_fds)[1] = (int)wfd;
    return 0;
}

static int64_t sys_dup2(int64_t old, int64_t new)
{
    struct file *f = fd_get(old);
    if (f == NULL || new < 0 || new >= FD_MAX)
        return -EBADF;
    if (old == new)
        return new;

    struct file **fds = thread_current_process()->fds;
    if (fds[new] != NULL)
        file_unref(fds[new]);
    file_ref(f);
    fds[new] = f;
    return new;
}

static int64_t sys_fstat(int64_t fd, uint64_t out)
{
    struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (!vmm_user_writable(out, sizeof(struct sys_stat)))
        return -EFAULT;

    struct sys_stat *st = (struct sys_stat *)out;
    st->type = f->type;
    st->size = f->vnode != NULL ? f->vnode->size : 0;
    return 0;
}

static int64_t sys_readdir(int64_t fd, uint64_t out)
{
    struct file *f = fd_get(fd);
    struct vfs_dirent d;

    if (f == NULL)
        return -EBADF;
    if (f->type != SYS_STAT_DIR)
        return -ENOTDIR;
    if (!vmm_user_writable(out, sizeof(struct sys_dirent)))
        return -EFAULT;

    if (vfs_readdir(f->vnode, f->offset, &d) < 0)
        return 0; // no more entries
    f->offset++;

    struct sys_dirent *u = (struct sys_dirent *)out;
    memcpy(u->name, d.name, sizeof(u->name));
    u->type = d.type;
    return 1;
}

// ---- processes ----

static int64_t sys_execve(struct interrupt_frame *f, uint64_t user_path, uint64_t user_argv)
{
    char path[PATH_MAX];
    char strings[ARGS_MAX_BYTES];
    char *argv[ARGS_MAX + 1];

    int64_t err = copy_string_from_user(path, user_path, sizeof(path));
    if (err == 0)
        err = copy_argv_from_user(argv, strings, user_argv);
    if (err < 0)
        return err;

    return process_execve(f, path, argv);
}

static int64_t sys_waitpid(int64_t pid, uint64_t user_status, uint64_t options)
{
    // checked first, so a bad pointer doesn't lose a child's status
    if (user_status != 0 && !vmm_user_writable(user_status, sizeof(int)))
        return -EFAULT;

    int status;
    int64_t result = process_waitpid(pid, &status, (int)options);

    // writable again: waiting may have taken a while, but nothing else runs in this address space
    if (result > 0 && user_status != 0 && vmm_user_writable(user_status, sizeof(int)))
        *(int *)user_status = status;
    return result;
}

static int64_t sys_sleep_ms(uint64_t ms)
{
    while (ms > 0)
    {
        if (signal_pending())
            return -EINTR;

        uint64_t step = ms < 10 ? ms : 10; // one tick, so a signal ends the sleep quickly
        timer_sleep_ms(step);
        ms -= step;
    }

    return 0;
}

// called from syscall_entry with interrupts enabled; the result goes into f->rax
void syscall_dispatch(struct interrupt_frame *f)
{
    uint64_t a1 = f->rdi, a2 = f->rsi, a3 = f->rdx;
    int64_t result;

    switch (f->rax)
    {
        case SYS_EXIT:      process_exit(W_EXITCODE(a1));
        case SYS_WRITE:     result = sys_write(a1, a2, a3); break;
        case SYS_SLEEP_MS:  result = sys_sleep_ms(a1); break;
        case SYS_READ:      result = sys_read(a1, a2, a3); break;
        case SYS_FORK:      result = process_fork(f); break;
        case SYS_EXECVE:    result = sys_execve(f, a1, a2); break;
        case SYS_WAITPID:   result = sys_waitpid(a1, a2, a3); break;
        case SYS_OPEN:      result = sys_open(a1, a2); break;
        case SYS_CLOSE:     result = sys_close(a1); break;
        case SYS_PIPE:      result = sys_pipe(a1); break;
        case SYS_DUP2:      result = sys_dup2(a1, a2); break;
        case SYS_FSTAT:     result = sys_fstat(a1, a2); break;
        case SYS_READDIR:   result = sys_readdir(a1, a2); break;
        case SYS_KILL:      result = process_kill(a1, (int)a2); break;
        case SYS_SIGNAL:    result = process_signal((int)a1, a2); break;
        case SYS_GETPID:    result = thread_current_process()->pid; break;
        case SYS_SETPGID:   result = process_setpgid(a1, a2); break;
        case SYS_GETPGID:   result = process_getpgid(a1); break;
        case SYS_TCSETPGRP: tty_set_foreground(a1); result = 0; break;
        default:            result = -ENOSYS; break;
    }

    f->rax = result;
    signal_deliver(); // a signal that arrived during the call ends the process here
}
