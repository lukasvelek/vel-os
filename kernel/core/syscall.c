#include <stdint.h>
#include "core/syscall.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/acpi.h"
#include "drivers/rtc.h"
#include "drivers/timer.h"
#include "drivers/tty.h"
#include "fs/devfs.h"
#include "fs/file.h"
#include "fs/pipe.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "net/socket.h"
#include "mm/pmm.h"
#include "mm/uspace.h"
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
    wrmsr(MSR_SFMASK, 0x40700); // clear tf, if, df and ac on entry (a user's ac would turn SMAP off)
}


// ---- user memory ----

// Copies a NUL-terminated user string into dst (size bytes): 0, or -EFAULT / -E2BIG.
static int64_t copy_string_from_user(char *dst, uint64_t src, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        if ((i == 0 || (src + i) % PAGE_SIZE == 0) && !user_readable(src + i, 1))
            return -EFAULT;

        user_access_begin();
        dst[i] = ((const char *)src)[i];
        user_access_end();
        if (dst[i] == '\0')
            return 0;
    }

    return -E2BIG;
}

// Copies a user string array (NULL-terminated pointers; a NULL array means empty) into
// strs, with the strings in buf (*used of ARGS_MAX_BYTES taken so far).
static int64_t copy_strings_from_user(char *strs[ARGS_MAX + 1], char *buf, size_t *used, uint64_t user_array)
{
    size_t n = 0;

    for (; user_array != 0; n++)
    {
        uint64_t slot = user_array + n * sizeof(uint64_t);
        if (slot < user_array || !user_readable(slot, sizeof(uint64_t)))
            return -EFAULT;

        user_access_begin();
        uint64_t str = *(const uint64_t *)slot;
        user_access_end();
        if (str == 0)
            break;
        if (n == ARGS_MAX)
            return -E2BIG;

        int64_t err = copy_string_from_user(buf + *used, str, ARGS_MAX_BYTES - *used);
        if (err < 0)
            return err;

        strs[n] = buf + *used;
        *used += strlen(strs[n]) + 1;
    }

    strs[n] = NULL;
    return 0;
}

static int64_t copy_from_user(void *dst, uint64_t src, size_t len)
{
    if (!user_readable(src, len))
        return -EFAULT;
    user_access_begin();
    memcpy(dst, (const void *)src, len);
    user_access_end();
    return 0;
}

static int64_t copy_to_user(uint64_t dst, const void *src, size_t len)
{
    if (!user_writable(dst, len))
        return -EFAULT;
    user_access_begin();
    memcpy((void *)dst, src, len);
    user_access_end();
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
    if (!user_writable(buf, len))
        return -EFAULT;
    user_access_begin(); // the file writes straight into the user's buffer
    int64_t n = f->ops->read(f, (void *)buf, len);
    user_access_end();
    return n;
}

static int64_t sys_write(int64_t fd, uint64_t buf, uint64_t len)
{
    struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (!user_readable(buf, len))
        return -EFAULT;
    user_access_begin(); // the file reads straight from the user's buffer
    int64_t n = f->ops->write(f, (const void *)buf, len);
    user_access_end();
    return n;
}

static int64_t sys_open(uint64_t user_path, uint64_t flags, uint64_t mode)
{
    char path[PATH_MAX];
    int64_t err = copy_string_from_user(path, user_path, sizeof(path));
    if (err < 0)
        return err;

    struct file *f = file_open(path, flags, mode & 07777 & ~thread_current_process()->umask, &err);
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
    if (!user_writable(user_fds, 2 * sizeof(int)))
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

    user_access_begin();
    ((int *)user_fds)[0] = (int)rfd;
    ((int *)user_fds)[1] = (int)wfd;
    user_access_end();
    return 0;
}

static int64_t sys_dup(int64_t fd)
{
    struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    file_ref(f);
    return fd_install(f);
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

    // pipes, sockets and the console have no vnode: they are the caller's, rw-------
    struct vnode *v = f->vnode;
    const struct cred *c = current_cred();
    struct sys_stat st = { .type = f->type, .size = v != NULL ? v->size : 0, .mode = v != NULL ? v->mode : 0600,
                           .uid = v != NULL ? v->uid : c->euid, .gid = v != NULL ? v->gid : c->egid };
    return copy_to_user(out, &st, sizeof(st));
}

static int64_t sys_stat(uint64_t user_path, uint64_t out)
{
    char path[PATH_MAX];
    int64_t err = copy_string_from_user(path, user_path, sizeof(path));
    if (err < 0)
        return err;

    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;
    uint32_t type = v->type == VFS_DIR ? SYS_STAT_DIR : v->type == VFS_DEV ? devfs_stat_type(v) : SYS_STAT_FILE;
    struct sys_stat st = { .type = type, .size = v->size, .mode = v->mode, .uid = v->uid, .gid = v->gid };
    vfs_put(v);
    return copy_to_user(out, &st, sizeof(st));
}

static int64_t sys_mkdir(uint64_t user_path, uint64_t mode)
{
    char path[PATH_MAX];
    int64_t err = copy_string_from_user(path, user_path, sizeof(path));
    return err < 0 ? err : vfs_create(path, VFS_DIR, mode & 07777 & ~thread_current_process()->umask, NULL);
}

static int64_t sys_chmod(uint64_t user_path, uint64_t mode)
{
    char path[PATH_MAX];
    int64_t err = copy_string_from_user(path, user_path, sizeof(path));
    return err < 0 ? err : vfs_chmod(path, mode & 07777);
}

static int64_t sys_chown(uint64_t user_path, uint64_t uid, uint64_t gid)
{
    char path[PATH_MAX];
    int64_t err = copy_string_from_user(path, user_path, sizeof(path));
    return err < 0 ? err : vfs_chown(path, (uint32_t)uid, (uint32_t)gid);
}

static int64_t sys_umask(uint64_t mask)
{
    struct process *p = thread_current_process();
    uint32_t old = p->umask;
    p->umask = mask & 0777;
    return old;
}

static int64_t sys_unlink(uint64_t user_path, uint64_t flags)
{
    char path[PATH_MAX];
    int64_t err = copy_string_from_user(path, user_path, sizeof(path));
    if (err == 0 && (flags & ~(uint64_t)AT_REMOVEDIR) != 0)
        err = -EINVAL;
    return err < 0 ? err : vfs_unlink(path, flags & AT_REMOVEDIR);
}

static int64_t sys_ftruncate(int64_t fd, int64_t size)
{
    struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (f->type != SYS_STAT_FILE || (f->flags & O_ACCMODE) == O_RDONLY || size < 0)
        return -EINVAL;
    return vfs_truncate(f->vnode, (uint64_t)size);
}

static int64_t sys_seek(int64_t fd, int64_t offset, uint64_t whence)
{
    struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (f->vnode == NULL) // pipes and the console
        return -ESPIPE;

    int64_t base;
    if (whence == SEEK_SET)
        base = 0;
    else if (whence == SEEK_CUR)
        base = (int64_t)f->offset;
    else if (whence == SEEK_END && f->type != SYS_STAT_DIR)
        base = (int64_t)f->vnode->size;
    else
        return -EINVAL;

    if ((offset > 0 && base > INT64_MAX - offset) || base + offset < 0)
        return -EINVAL;

    // shortcut: SEEK_CUR read the offset before taking the lock; a read or write by another
    // process sharing the file in between is lost from the result
    mutex_lock(&f->lock);
    f->offset = base + offset;
    mutex_unlock(&f->lock);
    return base + offset;
}

static int64_t sys_readdir(int64_t fd, uint64_t out)
{
    struct file *f = fd_get(fd);
    struct vfs_dirent d;

    if (f == NULL)
        return -EBADF;
    if (f->type != SYS_STAT_DIR)
        return -ENOTDIR;
    if (!user_writable(out, sizeof(struct sys_dirent)))
        return -EFAULT;

    mutex_lock(&f->lock);
    bool more = vfs_readdir(f->vnode, f->offset, &d) == 0;
    f->offset += more;
    mutex_unlock(&f->lock);
    if (!more)
        return 0; // no more entries

    struct sys_dirent *u = (struct sys_dirent *)out;
    user_access_begin();
    memcpy(u->name, d.name, sizeof(u->name));
    u->type = d.type == VFS_DIR ? SYS_STAT_DIR : d.type == VFS_DEV ? SYS_STAT_CHR : SYS_STAT_FILE;
    user_access_end();
    return 1;
}

// ---- sockets ----

static struct file *socket_get(int64_t fd, int64_t *err)
{
    struct file *f = fd_get(fd);
    *err = f == NULL ? -EBADF : f->type != SYS_STAT_SOCKET ? -ENOTSOCK : 0;
    return *err == 0 ? f : NULL;
}

static int64_t copy_addr_from_user(struct sys_sockaddr_in *addr, uint64_t user, uint64_t len)
{
    if (len < sizeof(*addr))
        return -EINVAL;
    return copy_from_user(addr, user, sizeof(*addr));
}

// checked before a call that would lose data if the address can't be written afterwards
static bool addr_writable(uint64_t user, uint64_t user_len)
{
    uint32_t len;
    return copy_from_user(&len, user_len, sizeof(len)) == 0 && (len == 0 || user_writable(user, len));
}

// as Linux: at most *user_len bytes of addr, then *user_len = its whole size
static int64_t copy_addr_to_user(uint64_t user, uint64_t user_len, const struct sys_sockaddr_in *addr)
{
    uint32_t len;
    if (copy_from_user(&len, user_len, sizeof(len)) < 0)
        return -EFAULT;
    if (len > 0 && copy_to_user(user, addr, len < sizeof(*addr) ? len : sizeof(*addr)) < 0)
        return -EFAULT;
    len = sizeof(*addr);
    return copy_to_user(user_len, &len, sizeof(len));
}

static int64_t sys_socket(int64_t domain, int64_t type, int64_t protocol)
{
    int64_t err;
    struct file *f = socket_open(domain, type, protocol, &err);
    return f != NULL ? fd_install(f) : err;
}

static int64_t sys_connect_bind(int64_t fd, uint64_t user_addr, uint64_t len, bool bind)
{
    struct sys_sockaddr_in addr;
    int64_t err;
    struct file *f = socket_get(fd, &err);
    if (f != NULL)
        err = copy_addr_from_user(&addr, user_addr, len);
    if (err < 0)
        return err;
    return bind ? socket_bind(f, &addr) : socket_connect(f, &addr);
}

static int64_t sys_listen(int64_t fd, int64_t backlog)
{
    int64_t err;
    struct file *f = socket_get(fd, &err);
    return f != NULL ? socket_listen(f, backlog) : err;
}

static int64_t sys_accept(int64_t fd, uint64_t user_addr, uint64_t user_len)
{
    int64_t err;
    struct file *f = socket_get(fd, &err);
    if (f == NULL)
        return err;
    if (user_addr != 0 && !addr_writable(user_addr, user_len))
        return -EFAULT;

    struct sys_sockaddr_in peer;
    struct file *conn = socket_accept(f, &peer, &err);
    if (conn == NULL)
        return err;
    if (user_addr != 0 && (err = copy_addr_to_user(user_addr, user_len, &peer)) < 0)
    {
        file_unref(conn);
        return err;
    }
    return fd_install(conn);
}

static int64_t sys_sendto(int64_t fd, uint64_t buf, uint64_t len, uint64_t flags, uint64_t user_addr, uint64_t addr_len)
{
    struct sys_sockaddr_in addr;
    int64_t err;
    struct file *f = socket_get(fd, &err);
    if (f == NULL)
        return err;
    if (!user_readable(buf, len))
        return -EFAULT;
    if (user_addr != 0 && (err = copy_addr_from_user(&addr, user_addr, addr_len)) < 0)
        return err;
    user_access_begin();
    int64_t n = socket_sendto(f, (const void *)buf, len, flags, user_addr != 0 ? &addr : NULL);
    user_access_end();
    return n;
}

static int64_t sys_recvfrom(int64_t fd, uint64_t buf, uint64_t len, uint64_t flags, uint64_t user_addr, uint64_t user_len)
{
    int64_t err;
    struct file *f = socket_get(fd, &err);
    if (f == NULL)
        return err;
    if (!user_writable(buf, len) || (user_addr != 0 && !addr_writable(user_addr, user_len)))
        return -EFAULT;

    struct sys_sockaddr_in from;
    user_access_begin();
    int64_t n = socket_recvfrom(f, (void *)buf, len, flags, user_addr != 0 ? &from : NULL);
    user_access_end();
    if (n >= 0 && user_addr != 0 && (err = copy_addr_to_user(user_addr, user_len, &from)) < 0)
        return err;
    return n;
}

static int64_t sys_shutdown(int64_t fd, int64_t how)
{
    int64_t err;
    struct file *f = socket_get(fd, &err);
    return f != NULL ? socket_shutdown(f, how) : err;
}

static int64_t sys_sockname(int64_t fd, uint64_t user_addr, uint64_t user_len, bool peer)
{
    struct sys_sockaddr_in addr;
    int64_t err;
    struct file *f = socket_get(fd, &err);
    if (f != NULL)
        err = socket_name(f, peer, &addr);
    return err < 0 ? err : copy_addr_to_user(user_addr, user_len, &addr);
}

static int64_t sys_poll(uint64_t user_fds, uint64_t n, int64_t timeout_ms)
{
    struct sys_pollfd fds[SOCKET_POLL_MAX];
    struct file *files[SOCKET_POLL_MAX];
    if (n > SOCKET_POLL_MAX)
        return -EINVAL;
    if (n > 0 && copy_from_user(fds, user_fds, n * sizeof(fds[0])) < 0)
        return -EFAULT;

    for (uint64_t i = 0; i < n; i++)
        files[i] = fds[i].fd >= 0 ? fd_get(fds[i].fd) : NULL;
    int64_t ready = socket_poll(files, fds, n, timeout_ms);
    if (ready >= 0 && n > 0 && copy_to_user(user_fds, fds, n * sizeof(fds[0])) < 0)
        return -EFAULT;
    return ready;
}

// ---- processes ----

static int64_t sys_execve(struct interrupt_frame *f, uint64_t user_path, uint64_t user_argv, uint64_t user_envp)
{
    char path[PATH_MAX];
    char strings[ARGS_MAX_BYTES];
    char *argv[ARGS_MAX + 1], *envp[ARGS_MAX + 1];
    size_t used = 0;

    int64_t err = copy_string_from_user(path, user_path, sizeof(path));
    if (err == 0)
        err = copy_strings_from_user(argv, strings, &used, user_argv);
    if (err == 0)
        err = copy_strings_from_user(envp, strings, &used, user_envp);
    if (err < 0)
        return err;

    return process_execve(f, path, argv, envp);
}

static int64_t sys_waitpid(int64_t pid, uint64_t user_status, uint64_t options)
{
    // checked first, so a bad pointer doesn't lose a child's status
    if (user_status != 0 && !user_writable(user_status, sizeof(int)))
        return -EFAULT;

    int status;
    int64_t result = process_waitpid(pid, &status, (int)options);

    // writable again: waiting may have taken a while, but nothing else runs in this address space
    if (result > 0 && user_status != 0 && user_writable(user_status, sizeof(int)))
    {
        user_access_begin();
        *(int *)user_status = status;
        user_access_end();
    }
    return result;
}

// shortcut: sleeps end on a timer tick, so they last at least ns rounded up to 10 ms; a timer queue would wake on time
static int64_t sys_nanosleep(uint64_t ns, uint64_t user_left)
{
    if (user_left != 0 && !user_writable(user_left, sizeof(uint64_t)))
        return -EFAULT;
    uint64_t now = timer_ns();
    uint64_t end = ns > UINT64_MAX - now ? UINT64_MAX : now + ns;

    while ((now = timer_ns()) < end)
    {
        if (signal_pending())
        {
            uint64_t left = end - now;
            if (user_left != 0 && copy_to_user(user_left, &left, sizeof(left)) < 0)
                return -EFAULT;
            return -EINTR;
        }
        timer_sleep_ms(1); // until the next tick, so a signal ends the sleep quickly
    }

    return 0;
}

static int64_t sys_reboot(uint64_t cmd)
{
    if (current_cred()->euid != 0)
        return -EPERM;
    if (cmd == RB_POWER_OFF)
        acpi_poweroff();
    if (cmd == RB_AUTOBOOT)
        acpi_reboot();
    return -EINVAL;
}

static int64_t sys_sigaction(int64_t sig, uint64_t user_act, uint64_t user_old)
{
    struct sys_sigaction act, old;
    if (user_act != 0 && copy_from_user(&act, user_act, sizeof(act)) < 0)
        return -EFAULT;
    if (user_old != 0 && !user_writable(user_old, sizeof(old)))
        return -EFAULT;

    int64_t err = process_sigaction((int)sig, user_act != 0 ? &act : NULL, user_old != 0 ? &old : NULL);
    if (err == 0 && user_old != 0)
        err = copy_to_user(user_old, &old, sizeof(old));
    return err;
}

static int64_t sys_sigprocmask(int64_t how, uint64_t user_set, uint64_t user_old)
{
    uint64_t set, old;
    if (user_set != 0 && copy_from_user(&set, user_set, sizeof(set)) < 0)
        return -EFAULT;
    if (user_old != 0 && !user_writable(user_old, sizeof(old)))
        return -EFAULT;

    int64_t err = process_sigprocmask((int)how, user_set != 0 ? &set : NULL, user_old != 0 ? &old : NULL);
    if (err == 0 && user_old != 0)
        err = copy_to_user(user_old, &old, sizeof(old));
    return err;
}

static int64_t sys_set_fs_base(uint64_t base)
{
    if (base >= USER_LIMIT) // a kernel or non-canonical address would fault in the kernel's wrmsr
        return -EINVAL;
    thread_set_fs_base(base);
    return 0;
}

static int64_t sys_clock_get(uint64_t clock)
{
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC)
        return -EINVAL;
    return (int64_t)(clock == CLOCK_REALTIME ? rtc_realtime_ns() : timer_ns());
}

// called from syscall_entry with interrupts enabled; the result goes into f->rax
void syscall_dispatch(struct interrupt_frame *f)
{
    uint64_t a1 = f->rdi, a2 = f->rsi, a3 = f->rdx, a4 = f->r10, a5 = f->r8, a6 = f->r9;
    struct uspace *mem = &thread_current_process()->mem;
    int64_t result;

    switch (f->rax)
    {
        case SYS_EXIT:        process_exit(W_EXITCODE(a1));
        case SYS_WRITE:       result = sys_write(a1, a2, a3); break;
        case SYS_NANOSLEEP:   result = sys_nanosleep(a1, a2); break;
        case SYS_REBOOT:      result = sys_reboot(a1); break;
        case SYS_READ:        result = sys_read(a1, a2, a3); break;
        case SYS_FORK:        result = process_fork(f); break;
        case SYS_EXECVE:      result = sys_execve(f, a1, a2, a3); break;
        case SYS_WAITPID:     result = sys_waitpid(a1, a2, a3); break;
        case SYS_OPEN:        result = sys_open(a1, a2, a3); break;
        case SYS_CLOSE:       result = sys_close(a1); break;
        case SYS_PIPE:        result = sys_pipe(a1); break;
        case SYS_DUP:         result = sys_dup(a1); break;
        case SYS_DUP2:        result = sys_dup2(a1, a2); break;
        case SYS_FSTAT:       result = sys_fstat(a1, a2); break;
        case SYS_STAT:        result = sys_stat(a1, a2); break;
        case SYS_MKDIR:       result = sys_mkdir(a1, a2); break;
        case SYS_UNLINK:      result = sys_unlink(a1, a2); break;
        case SYS_FTRUNCATE:   result = sys_ftruncate(a1, (int64_t)a2); break;
        case SYS_SEEK:        result = sys_seek(a1, (int64_t)a2, a3); break;
        case SYS_READDIR:     result = sys_readdir(a1, a2); break;
        case SYS_KILL:        result = process_kill(a1, (int)a2); break;
        case SYS_SIGACTION:   result = sys_sigaction(a1, a2, a3); break;
        case SYS_SIGPROCMASK: result = sys_sigprocmask(a1, a2, a3); break;
        case SYS_SIGRETURN:   process_sigreturn(f); result = f->rax; break; // keeps the restored rax
        case SYS_GETPID:      result = thread_current_process()->pid; break;
        case SYS_GETPPID:     result = process_getppid(); break;
        case SYS_SETPGID:     result = process_setpgid(a1, a2); break;
        case SYS_GETPGID:     result = process_getpgid(a1); break;
        case SYS_TCSETPGRP:   tty_set_foreground(a1); result = 0; break;
        case SYS_TCGETPGRP:   result = tty_foreground(); break;
        case SYS_SOCKET:      result = sys_socket(a1, a2, a3); break;
        case SYS_CONNECT:     result = sys_connect_bind(a1, a2, a3, false); break;
        case SYS_BIND:        result = sys_connect_bind(a1, a2, a3, true); break;
        case SYS_LISTEN:      result = sys_listen(a1, a2); break;
        case SYS_ACCEPT:      result = sys_accept(a1, a2, a3); break;
        case SYS_SENDTO:      result = sys_sendto(a1, a2, a3, a4, a5, a6); break;
        case SYS_RECVFROM:    result = sys_recvfrom(a1, a2, a3, a4, a5, a6); break;
        case SYS_SHUTDOWN:    result = sys_shutdown(a1, a2); break;
        case SYS_GETSOCKNAME: result = sys_sockname(a1, a2, a3, false); break;
        case SYS_GETPEERNAME: result = sys_sockname(a1, a2, a3, true); break;
        case SYS_POLL:        result = sys_poll(a1, a2, (int32_t)a3); break;
        case SYS_MMAP:        result = uspace_mmap(mem, a1, a2, a3, a4); break; // a5, a6: fd and offset, unused
        case SYS_MUNMAP:      result = uspace_munmap(mem, a1, a2); break;
        case SYS_MPROTECT:    result = uspace_mprotect(mem, a1, a2, a3); break;
        case SYS_BRK:         result = (int64_t)uspace_brk(mem, a1); break;
        case SYS_SET_FS_BASE: result = sys_set_fs_base(a1); break;
        case SYS_CLOCK_GET:   result = sys_clock_get(a1); break;
        case SYS_GETUID:      result = current_cred()->ruid; break;
        case SYS_GETEUID:     result = current_cred()->euid; break;
        case SYS_GETGID:      result = current_cred()->rgid; break;
        case SYS_GETEGID:     result = current_cred()->egid; break;
        case SYS_SETUID:      result = process_setuid(a1); break;
        case SYS_SETGID:      result = process_setgid(a1); break;
        case SYS_CHMOD:       result = sys_chmod(a1, a2); break;
        case SYS_CHOWN:       result = sys_chown(a1, a2, a3); break;
        case SYS_UMASK:       result = sys_umask(a1); break;
        case SYS_TTY_ECHO:    result = tty_echo((int64_t)a1 < 0 ? -1 : a1 != 0); break;
        default:              result = -ENOSYS; break;
    }

    f->rax = result;
    signal_deliver(f); // a signal that arrived during the call: its handler runs (or the process ends) now
}
