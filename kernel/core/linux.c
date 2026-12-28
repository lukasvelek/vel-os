#include <stdint.h>
#include "arch/frame.h"
#include "arch/percpu.h"
#include "core/syscall_impl.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/seccomp.h"
#include "core/kprintf.h"
#include "drivers/rtc.h"
#include "drivers/timer.h"
#include "fs/epoll.h"
#include "fs/fuse.h"
#include "fs/tmpfs.h"
#include "fs/sysvshm.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/uspace.h"
#include "mm/vmm.h"
#include "net/socket.h"

// Linux programs (M50a): Linux's system call numbers and structures on top of VEL OS's own calls, which already use its
// flags and errno. docs/DESIGN.md, "How M50a works". What is missing says ENOSYS, and C libraries know what to do then.

#define NATIVE(...) NATIVE_(__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define NATIVE_(nr, a1, a2, a3, a4, a5, a6, ...) syscall_native(f, nr, (uint64_t)(a1), (uint64_t)(a2), (uint64_t)(a3), (uint64_t)(a4), (uint64_t)(a5), (uint64_t)(a6))

#define NSEC 1000000000LL

struct linux_sigaction { uint64_t handler, flags, restorer, mask; };

// Pids in a namespace of clone's (struct process, pid_base): a call's argument, where 0 and -1 mean something else and other
// negative ones are groups, and a result, which is 0 for what is outside
static int64_t pid_in(int64_t n)
{
    int64_t base = thread_current_process()->pid_base;
    return n > 0 ? n + base : n < -1 ? n - base : n;
}

static int64_t pid_out(int64_t n)
{
    int64_t base = thread_current_process()->pid_base;
    return n <= 0 ? n : n > base ? n - base : 0;
}

void linux_path(char *path, size_t root_len)
{
    char *p = path + root_len;
    const size_t n = sizeof(LINUX_ROOT) - 1;
    if (strncmp(p, LINUX_ROOT, n) == 0 && (p[n] == '/' || p[n] == '\0')) // a path it got from us (getcwd's, "..")
        memmove(p, p + n, strlen(p + n) + 1);
    if (strcmp(p, "/proc/self/exe") == 0)
    {
        char exe[VFS_PATH_MAX];
        if (uspace_program(&thread_current_process()->mem, exe, sizeof(exe)) > 0 && strncmp(exe, path, root_len) == 0)
            memcpy(path, exe, strlen(exe) + 1); // not out of a root it entered since
        return;
    }
    if (p[0] == '\0' || p[1] == '\0') // the root directory is the real one
    {
        if (path[0] == '\0')
            memcpy(path, "/", 2);
        return;
    }
    if (vfs_linux_shared(p))
        return;
    char try[VFS_PATH_MAX];
    size_t len = strlen(p);
    if (root_len + n + len >= sizeof(try))
        return;
    memcpy(try, path, root_len);
    memcpy(try + root_len, LINUX_ROOT, n);
    memcpy(try + root_len + n, p, len + 1);
    struct vnode *v = vfs_lookup_link(try);
    if (v == NULL)
        return;
    vfs_put(v);
    memcpy(path, try, root_len + n + len + 1);
}

// "/compat/linux/usr" is "/usr" to the program
static const char *outside(const char *path)
{
    const size_t n = sizeof(LINUX_ROOT) - 1;
    path = inside_root(path);
    if (strncmp(path, LINUX_ROOT, n) != 0 || (path[n] != '/' && path[n] != '\0'))
        return path;
    return path[n] == '\0' ? "/" : path + n;
}

// nanoseconds of the user's struct timespec, or timeval (unit 1000); -errno
static int64_t read_time(uint64_t user, int64_t unit)
{
    struct timespec64 t;
    if (copy_from_user(&t, user, sizeof(t)) < 0)
        return -EFAULT;
    if (t.sec < 0 || t.nsec < 0 || t.nsec >= NSEC / unit)
        return -EINVAL;
    return t.sec > INT64_MAX / NSEC - 1 ? INT64_MAX : t.sec * NSEC + t.nsec * unit;
}

static int64_t write_time(uint64_t user, int64_t ns, int64_t unit)
{
    struct timespec64 t = { ns / NSEC, ns % NSEC / unit };
    return copy_to_user(user, &t, sizeof(t));
}

// a poll timeout in ms from a user's time, rounded up; none (0): -1, for ever. false: *err says why
static bool read_timeout(uint64_t user, int64_t unit, int64_t *ms, int64_t *err)
{
    *ms = -1;
    if (user == 0)
        return true;
    int64_t ns = *err = read_time(user, unit);
    *ms = ns > INT64_MAX - 999999 ? -1 : (ns + 999999) / 1000000;
    return ns >= 0;
}

static bool realtime(uint64_t clock)
{
    return clock == 0 || clock == 5; // CLOCK_REALTIME, _COARSE
}

// shortcut: a process's and a thread's cpu time are the time since boot (no accounting yet), as in the C library
static int64_t clock_now(uint64_t clock)
{
    return clock > 9 ? -EINVAL : (int64_t)(realtime(clock) ? rtc_realtime_ns() : timer_ns());
}

// a signal mask for the length of the call; user 0: none
static int64_t call_mask(uint64_t user, uint64_t size)
{
    uint64_t mask;
    if (user == 0)
        return 0;
    if (size != 8)
        return -EINVAL;
    if (copy_from_user(&mask, user, 8) < 0)
        return -EFAULT;
    process_mask_call(mask << 1); // Linux: bit n - 1 is signal n
    return 0;
}

static uint32_t stat_type(uint32_t type)
{
    switch (type)
    {
        case SYS_STAT_DIR:  return 0040000;
        case SYS_STAT_TTY: case SYS_STAT_CHR: return 0020000;
        case SYS_STAT_BLK:  return 0060000;
        case SYS_STAT_PIPE_READ: case SYS_STAT_PIPE_WRITE: return 0010000;
        case SYS_STAT_SOCKET: return 0140000;
        case SYS_STAT_LINK: return 0120000;
        case SYS_STAT_EPOLL: case SYS_STAT_EVENTFD: case SYS_STAT_INOTIFY: return 0;
        default:            return 0100000;
    }
}

static int64_t put_stat(uint64_t out, const struct sys_stat *s)
{
    struct linux_stat l = { .dev = s->dev, .ino = s->ino, .nlink = s->nlink, .mode = stat_type(s->type) | s->mode, .uid = s->uid, .gid = s->gid,
                            .size = (int64_t)s->size, .blksize = 4096, .blocks = (int64_t)((s->size + 511) / 512),
                            .atime.sec = s->atime, .mtime.sec = s->mtime, .ctime.sec = s->ctime };
    return copy_to_user(out, &l, sizeof(l));
}

static int64_t linux_stat(uint64_t path, uint64_t out, bool follow)
{
    struct sys_stat st;
    int64_t err = stat_path(path, follow, &st);
    return err < 0 ? err : put_stat(out, &st);
}

static int64_t linux_fstat(int64_t fd, uint64_t out)
{
    struct sys_stat st;
    int64_t err = stat_fd(fd, &st);
    return err < 0 ? err : put_stat(out, &st);
}

// AT_EMPTY_PATH with no path: the call is about the descriptor itself
static bool empty_path(uint64_t path, uint64_t flags)
{
    char c = 0;
    return (flags & 0x1000) && (path == 0 || (copy_from_user(&c, path, 1) == 0 && c == '\0'));
}

static int64_t linux_getdents(int64_t fd, uint64_t out, uint64_t size)
{
    struct __attribute__((packed)) { uint64_t ino, off; uint16_t reclen; uint8_t type; char name[VFS_NAME_MAX + 1 + 8]; } e;
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (f->type != SYS_STAT_DIR)
        return -ENOTDIR;
    uint64_t used = 0;
    int64_t err = 0;
    struct vfs_dirent d;
    mutex_lock(&f->lock);
    int got = 0;
    while (err == 0 && (got = vfs_readdir(f->vnode, f->offset, &d)) == 0)
    {
        size_t n = strlen(d.name) + 1, len = (19 + n + 7) & ~7UL;
        if (used + len > size)
        {
            err = used == 0 ? -EINVAL : 0;
            break;
        }
        memset(&e, 0, sizeof(e));
        e.ino = d.next; // not its real number, which vfs_readdir doesn't tell; only 0 would mean something
        e.off = d.next;
        e.reclen = (uint16_t)len;
        e.type = d.type == VFS_DIR ? 4 : d.type == VFS_DEV ? 2 : d.type == VFS_DISK ? 6 : d.type == VFS_LINK ? 10 : d.type == VFS_SOCK ? 12 : 8;
        memcpy(e.name, d.name, n);
        err = copy_to_user(out + used, &e, len);
        if (err == 0)
        {
            used += len;
            f->offset = d.next;
        }
    }
    mutex_unlock(&f->lock);
    return err < 0 ? err : used == 0 && got < -1 ? got : (int64_t)used;
}

// readv, writev and with an offset preadv, pwritev
// shortcut: one call per buffer, so writev to a datagram socket sends one datagram each; sendmsg sends one
static int64_t linux_iov(struct interrupt_frame *f, int64_t fd, uint64_t iov, uint64_t n, int64_t offset, bool write)
{
    int64_t done = 0;
    if (n > 1024)
        return -EINVAL;
    for (uint64_t i = 0; i < n; i++)
    {
        struct sys_iovec v;
        int64_t r = copy_from_user(&v, iov + i * sizeof(v), sizeof(v));
        if (r == 0 && v.len == 0)
            continue;
        if (r == 0 && done > 0 && !write && offset < 0) // what has come is enough: no waiting for more
        {
            AUTO_FILE struct file *file = fd_get(fd);
            if (file == NULL || (file->ops->poll != NULL && !(file->ops->poll(file, SYS_POLLIN) & SYS_POLLIN)))
                break;
        }
        if (r == 0)
            r = offset < 0 ? NATIVE(write ? SYS_WRITE : SYS_READ, fd, v.base, v.len)
                           : NATIVE(write ? SYS_PWRITE : SYS_PREAD, fd, v.base, v.len, offset + done);
        if (r < 0)
            return done > 0 ? done : r;
        done += r;
        if ((uint64_t)r < v.len)
            break;
    }
    return done;
}

// writev: an answer to /dev/fuse is one write, in pieces as it may be
static int64_t linux_writev(struct interrupt_frame *f, int64_t fd, uint64_t iov, uint64_t n)
{
    AUTO_FILE struct file *file = fd_get(fd);
    if (file == NULL || !is_fuse(file))
        return linux_iov(f, fd, iov, n, -1, true);
    const size_t most = 128 * 1024 + 4096;
    size_t len = 0;
    int64_t r = 0;
    uint8_t *all = kmalloc(most);
    for (uint64_t i = 0; i < n && r == 0; i++)
    {
        struct sys_iovec v;
        r = copy_from_user(&v, iov + i * sizeof(v), sizeof(v));
        if (r == 0 && v.len > most - len)
            r = -EINVAL;
        if (r == 0)
            r = copy_from_user(all + len, v.base, v.len);
        len += r == 0 ? v.len : 0;
    }
    if (r == 0)
        r = file->ops->write(file, all, len);
    kfree(all);
    return r;
}

#define SELECT_MAX 1024 // descriptors in an fd_set
static int64_t linux_select(uint64_t n, const uint64_t user[3], int64_t timeout_ms)
{
    if (n > SELECT_MAX)
        n = SELECT_MAX;
    uint64_t in[3][SELECT_MAX / 64] = { 0 }, out[3][SELECT_MAX / 64] = { 0 };
    size_t bytes = (n + 63) / 64 * 8;
    for (int s = 0; s < 3; s++)
        if (user[s] != 0 && copy_from_user(in[s], user[s], bytes) < 0)
            return -EFAULT;
    struct sys_pollfd *fds = kmalloc((n + 1) * sizeof(*fds));
    uint64_t count = 0;
    for (uint64_t fd = 0; fd < n; fd++)
    {
        #define IN(s) (in[s][fd / 64] >> (fd % 64) & 1)
        if (IN(0) || IN(1) || IN(2))
            fds[count++] = (struct sys_pollfd){ .fd = (int32_t)fd, .events = (int16_t)((IN(0) ? SYS_POLLIN : 0) | (IN(1) ? SYS_POLLOUT : 0)) };
    }
    int64_t r = poll_fds(fds, count, timeout_ms);
    if (r >= 0)
        r = 0;
    for (uint64_t i = 0; r >= 0 && i < count; i++)
    {
        uint64_t fd = (uint64_t)fds[i].fd, bit = 1ULL << (fd % 64);
        if (fds[i].revents & SYS_POLLNVAL)
            r = -EBADF;
        else
        {
            if (IN(0) && (fds[i].revents & (SYS_POLLIN | SYS_POLLHUP | SYS_POLLERR)))
                out[0][fd / 64] |= bit, r++;
            if (IN(1) && (fds[i].revents & (SYS_POLLOUT | SYS_POLLERR)))
                out[1][fd / 64] |= bit, r++;
        }
    }
    kfree(fds);
    for (int s = 0; r >= 0 && s < 3; s++)
        if (user[s] != 0 && copy_to_user(user[s], out[s], bytes) < 0)
            r = -EFAULT;
    return r;
}

// *addr = new if it is *old; *old is what was there
static int64_t user_compare_swap(uint64_t addr, uint32_t *old, uint32_t new)
{
    if (addr % 4 != 0)
        return -EINVAL;
    if (!user_writable(addr, 4)) // brings the page in, a copy of its own after a fork
        return -EFAULT;
    struct uspace *mem = &thread_current_process()->mem;
    mutex_lock(&mem->lock); // keeps the page where it is
    uint64_t e = vmm_user_entry(addr);
    bool ok = (e & PTE_PRESENT) && (e & PTE_USER) && (e & PTE_WRITE);
    if (ok)
        __atomic_compare_exchange_n((uint32_t *)PHYS_TO_VIRT((e & PTE_ADDR) + addr % PAGE_SIZE), old, new, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    mutex_unlock(&mem->lock);
    return ok ? 0 : -EFAULT;
}

#define FUTEX_WAITERS  0x80000000u
#define FUTEX_TID_MASK 0x3FFFFFFFu

// FUTEX_LOCK_PI until deadline (CLOCK_REALTIME, INT64_MAX: for ever) and FUTEX_UNLOCK_PI: the word is the owner's thread id,
// with FUTEX_WAITERS if the owner must call us to unlock it. Swift's locks are these.
// shortcut: the owner doesn't inherit a waiter's priority; when a program's real-time threads miss their time for it
static int64_t linux_futex_pi(struct interrupt_frame *f, uint64_t addr, bool lock, int64_t deadline)
{
    uint32_t self = (uint32_t)pid_out(NATIVE(SYS_GETTID)), waiters = 0, word = 0;
    for (;;)
    {
        uint32_t seen = word;
        // only a free word is taken, only one's own is given back
        bool ours = (seen & FUTEX_TID_MASK) == (lock ? 0 : self);
        int64_t r = user_compare_swap(addr, &word, !ours ? seen : lock ? self | waiters : 0);
        if (r < 0)
            return r;
        if (word != seen)
            continue; // again with what is there
        if (!lock)
            return ours ? NATIVE(SYS_FUTEX, addr, SYS_FUTEX_WAKE, 1) : -EPERM;
        if (ours)
            return 0;
        if ((word & FUTEX_TID_MASK) == self)
            return -EDEADLK;
        if (!(word & FUTEX_WAITERS))
        {
            if ((r = user_compare_swap(addr, &word, seen | FUTEX_WAITERS)) < 0)
                return r;
            if (word != seen)
                continue;
            word |= FUTEX_WAITERS;
        }
        waiters = FUTEX_WAITERS; // a wake wakes everyone: who takes it next can't know whether others sleep again
        int64_t left = deadline == INT64_MAX ? INT64_MAX : deadline - (int64_t)rtc_realtime_ns();
        r = left <= 0 ? -ETIMEDOUT : NATIVE(SYS_FUTEX, addr, SYS_FUTEX_WAIT, word, left == INT64_MAX ? UINT64_MAX : (uint64_t)left);
        if (r == -EINTR) // its callers take any return for the lock
            thread_user(thread_current())->restart_always = true;
        if (r < 0 && r != -EAGAIN)
            return r;
    }
}

static int64_t linux_futex(struct interrupt_frame *f, uint64_t addr, uint32_t op, uint32_t val, uint64_t a4, uint32_t val3)
{
    uint64_t timeout = UINT64_MAX;
    switch (op & 0x7F) // without FUTEX_PRIVATE_FLAG and FUTEX_CLOCK_REALTIME
    {
        case 9: // FUTEX_WAIT_BITSET: until a point in time
        case 0: // FUTEX_WAIT: for a time
            if ((op & 0x7F) == 9 && val3 == 0)
                return -EINVAL;
            if (a4 != 0)
            {
                int64_t t = read_time(a4, 1);
                if (t < 0)
                    return t;
                int64_t now = (op & 0x7F) == 0 ? 0 : (int64_t)(op & 0x100 ? rtc_realtime_ns() : timer_ns());
                timeout = t > now ? (uint64_t)(t - now) : 0;
            }
            return NATIVE(SYS_FUTEX, addr, SYS_FUTEX_WAIT, val, timeout);
        case 4: // FUTEX_CMP_REQUEUE
        {
            uint32_t word;
            if (addr % 4 != 0 || copy_from_user(&word, addr, 4) < 0)
                return -EFAULT;
            if (word != val3)
                return -EAGAIN;
        }
        // fall through: everyone wakes instead of moving to the other word, and looks again
        case 1: case 3: case 10: // FUTEX_WAKE, FUTEX_REQUEUE, FUTEX_WAKE_BITSET
            return NATIVE(SYS_FUTEX, addr, SYS_FUTEX_WAKE, val); // 0: how many woke isn't known
        case 6: case 7: // FUTEX_LOCK_PI, FUTEX_UNLOCK_PI
        {
            bool lock = (op & 0x7F) == 6;
            int64_t t = lock && a4 != 0 ? read_time(a4, 1) : INT64_MAX;
            return t < 0 ? t : linux_futex_pi(f, addr, lock, t);
        }
        default:
            return -ENOSYS;
    }
}

#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_VFORK          0x00004000
#define CLONE_THREAD         0x00010000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID   0x01000000
#define CLONE_NAMESPACES     0x7E020080 // CLONE_NEW*

static int64_t linux_clone(struct interrupt_frame *f, uint64_t flags, uint64_t stack, uint64_t ptid, uint64_t ctid, uint64_t tls)
{
    // root may start a process in a pid namespace of its own and without a network: what Chromium's setuid sandbox needs
    const uint64_t known = FORK_NEWPID | FORK_NEWNET;
    if (flags & CLONE_NAMESPACES)
    {
        if ((flags & CLONE_NAMESPACES & ~known) || (flags & CLONE_THREAD) || ((flags & FORK_NEWPID) && thread_current_process()->pidns != 0))
            return -EINVAL; // shortcut: no namespace inside another
        if (current_cred()->euid != 0)
            return -EPERM;
    }
    if (flags & CLONE_THREAD)
        return !(flags & CLONE_VM) ? -EINVAL
             : pid_out(process_clone(f, stack, flags & CLONE_SETTLS ? tls : thread_fs_base(), flags & CLONE_PARENT_SETTID ? ptid : 0,
                             flags & CLONE_CHILD_CLEARTID ? ctid : 0, NULL));
    // CLONE_VM | CLONE_VFORK (posix_spawn, vfork): the child gets a copy of the memory, see struct vfork in process.c
    if ((flags & CLONE_VM) && !(flags & CLONE_VFORK))
        return -EINVAL;
    int64_t pid = pid_out(process_fork(f, stack, flags & CLONE_CHILD_SETTID ? ctid : 0, flags & (CLONE_FS | CLONE_VFORK | known)));
    if (pid > 0 && (flags & CLONE_PARENT_SETTID))
        copy_to_user(ptid, &(int32_t){ (int32_t)pid }, sizeof(int32_t));
    return pid;
}

static int64_t linux_sigaction(int64_t sig, uint64_t user_new, uint64_t user_old, uint64_t size)
{
    struct linux_sigaction l;
    struct sys_sigaction act, old;
    if (size != 8)
        return -EINVAL;
    if (user_new != 0)
    {
        if (copy_from_user(&l, user_new, sizeof(l)) < 0)
            return -EFAULT;
        act = (struct sys_sigaction){ .handler = l.handler, .flags = l.flags, .restorer = l.restorer, .mask = l.mask << 1 };
    }
    int64_t err = process_sigaction((int)sig, user_new != 0 ? &act : NULL, &old);
    if (err < 0 || user_old == 0)
        return err;
    l = (struct linux_sigaction){ old.handler, old.flags, old.restorer, old.mask >> 1 };
    return copy_to_user(user_old, &l, sizeof(l));
}

static int64_t linux_sigprocmask(int how, uint64_t user_set, uint64_t user_old, uint64_t size)
{
    uint64_t set = 0, old;
    if (size != 8)
        return -EINVAL;
    if (user_set != 0 && copy_from_user(&set, user_set, 8) < 0)
        return -EFAULT;
    set <<= 1;
    int64_t err = process_sigprocmask(how, user_set != 0 ? &set : NULL, &old);
    old >>= 1;
    return err < 0 || user_old == 0 ? err : copy_to_user(user_old, &old, 8);
}

int64_t sys_sigaltstack(uint64_t user_new, uint64_t user_old, uint64_t rsp)
{
    struct { uint64_t sp; int32_t flags, pad; uint64_t size; } s;
    struct thread_user *u = thread_user(thread_current());
    bool on = rsp - u->alt_sp <= u->alt_size && u->alt_size != 0;
    uint64_t sp = u->alt_sp, size = u->alt_size;
    if (user_new != 0)
    {
        if (copy_from_user(&s, user_new, sizeof(s)) < 0)
            return -EFAULT;
        if (on)
            return -EPERM;
        if (!(s.flags & SS_DISABLE) && (s.size < 2048 || s.sp >= USER_LIMIT || s.size > USER_LIMIT - s.sp))
            return s.size < 2048 ? -ENOMEM : -EINVAL;
        u->alt_sp = s.flags & SS_DISABLE ? 0 : s.sp;
        u->alt_size = s.flags & SS_DISABLE ? 0 : s.size;
    }
    if (user_old == 0)
        return 0;
    s.sp = sp;
    s.flags = size == 0 ? SS_DISABLE : on ? 1 : 0; // SS_ONSTACK
    s.pad = 0;
    s.size = size;
    return copy_to_user(user_old, &s, sizeof(s));
}

static int64_t linux_uname(uint64_t out)
{
    // the release is one glibc and others accept; it isn't a promise of that Linux's every call
    char u[6][65] = { "Linux", "velos", "6.1.0-velos", "VEL OS", "x86_64", "" };
    return copy_to_user(out, u, sizeof(u));
}

static int64_t linux_sysinfo(uint64_t out)
{
    struct {
        int64_t uptime;
        uint64_t loads[3], total, free, shared, buffers, swap_total, swap_free;
        uint16_t procs, pad;
        uint64_t high_total, high_free;
        uint32_t unit;
    } i = { .uptime = (int64_t)(timer_ns() / NSEC), .total = pmm_usable_pages() * PAGE_SIZE, .free = pmm_free_pages() * PAGE_SIZE, .procs = 1, .unit = 1 };
    _Static_assert(sizeof(i) == 112, "Linux's struct sysinfo");
    return copy_to_user(out, &i, sizeof(i));
}

static int64_t linux_rlimit(struct interrupt_frame *f, uint64_t resource, uint64_t user_new, uint64_t user_old)
{
    if (resource > 15)
        return -EINVAL;
    if (resource == SYS_RLIMIT_NPROC || resource == SYS_RLIMIT_NOFILE || resource == SYS_RLIMIT_MEMLOCK || resource == SYS_RLIMIT_CORE || resource == SYS_RLIMIT_AS)
        return NATIVE(SYS_RLIMIT, resource, user_new, user_old);
    uint64_t l[2] = { resource == 3 ? 8 << 20 : UINT64_MAX, UINT64_MAX }; // RLIMIT_STACK; the others are accepted and ignored
    return user_old == 0 ? 0 : copy_to_user(user_old, l, sizeof(l));
}

// setresuid and setresgid: -1 keeps an id. shortcut: only the combinations VEL OS's own calls can do
static int64_t linux_setres(struct interrupt_frame *f, uint32_t r, uint32_t e, uint32_t s, bool group)
{
    const uint32_t keep = UINT32_MAX;
    if (r == keep && e == keep)
        return s == keep ? 0 : -EINVAL;
    if (r == keep)
        return s != keep ? -EINVAL : NATIVE(group ? SYS_SETEGID : SYS_SETEUID, e);
    return (e != keep && e != r) || (s != keep && s != r) ? -EINVAL : NATIVE(group ? SYS_SETGID : SYS_SETUID, r);
}

static int64_t linux_getres(uint64_t r, uint64_t e, uint64_t s, bool group)
{
    const struct cred *c = &thread_current_process()->cred;
    uint32_t id[3] = { group ? c->rgid : c->ruid, group ? c->egid : c->euid, group ? c->sgid : c->suid };
    return copy_to_user(r, &id[0], 4) < 0 || copy_to_user(e, &id[1], 4) < 0 || copy_to_user(s, &id[2], 4) < 0 ? -EFAULT : 0;
}

static int64_t linux_utimens(struct interrupt_frame *f, uint64_t path, uint64_t user_times)
{
    struct timespec64 t[2] = { { 0, 0x3FFFFFFF }, { 0, 0x3FFFFFFF } }; // UTIME_NOW
    if (user_times != 0 && copy_from_user(t, user_times, sizeof(t)) < 0)
        return -EFAULT;
    int64_t s[2];
    for (int i = 0; i < 2; i++)
        s[i] = t[i].nsec == 0x3FFFFFFF ? SYS_UTIME_NOW : t[i].nsec == 0x3FFFFFFE ? SYS_UTIME_OMIT : t[i].sec;
    return NATIVE(SYS_UTIMENS, path, s[0], s[1]);
}

static int64_t linux_readlink(struct interrupt_frame *f, uint64_t path, uint64_t buf, uint64_t size)
{
    char raw[sizeof("/proc/self/exe")];
    if (copy_string_from_user(raw, path, sizeof(raw)) == 0 && strcmp(raw, "/proc/self/exe") == 0)
    {
        char exe[VFS_PATH_MAX];
        int64_t n = uspace_program(&thread_current_process()->mem, exe, sizeof(exe));
        if (n < 0)
            return n;
        if (thread_current_process()->root[0] != '\0' && inside_root(exe) == exe)
            return -ENOENT;
        const char *p = outside(exe);
        n = (int64_t)strlen(p);
        if ((uint64_t)n > size)
            n = (int64_t)size;
        return copy_to_user(buf, p, (size_t)n) < 0 ? -EFAULT : n;
    }
    return NATIVE(SYS_READLINK, path, buf, size);
}

static int64_t linux_ioctl(struct interrupt_frame *f, int64_t fd, uint64_t request, uint64_t arg)
{
    switch (request)
    {
        case 0x5401: case 0x5402: case 0x5403: case 0x5404: // TCGETS, TCSETS, TCSETSW, TCSETSF
            return NATIVE(SYS_IOCTL, fd, request - 0x5401 + SYS_LINUX_TCGETS, arg);
        case 0x802C542A: // TCGETS2: the speeds follow
        {
            int64_t r = NATIVE(SYS_IOCTL, fd, SYS_LINUX_TCGETS, arg);
            uint32_t speeds[2] = { 38400, 38400 };
            return r < 0 ? r : copy_to_user(arg + 36, speeds, sizeof(speeds));
        }
        case 0x402C542B: case 0x402C542C: case 0x402C542D: // TCSETS2, TCSETSW2, TCSETSF2
            return NATIVE(SYS_IOCTL, fd, request - 0x402C542B + SYS_LINUX_TCSETS, arg);
        case 0x5450: case 0x5451: // FIONCLEX, FIOCLEX
            return NATIVE(SYS_FCNTL, fd, F_SETFD, request == 0x5451 ? FD_CLOEXEC : 0);
        case 0x5421: // FIONBIO
        {
            int32_t on;
            int64_t flags = NATIVE(SYS_FCNTL, fd, F_GETFL);
            if (flags < 0)
                return flags;
            if (copy_from_user(&on, arg, sizeof(on)) < 0)
                return -EFAULT;
            return NATIVE(SYS_FCNTL, fd, F_SETFL, on ? flags | O_NONBLOCK : flags & ~O_NONBLOCK);
        }
        default:
            return NATIVE(SYS_IOCTL, fd, request, arg);
    }
}

static int64_t linux_sleep(struct interrupt_frame *f, uint64_t clock, bool absolute, uint64_t request, uint64_t left)
{
    int64_t ns = read_time(request, 1), now = clock_now(clock);
    if (ns < 0 || now < 0)
        return ns < 0 ? ns : now;
    if (absolute)
        return NATIVE(SYS_NANOSLEEP, ns > now ? ns - now : 0, 0);
    if (left != 0 && !user_writable(left, sizeof(struct timespec64)))
        return -EFAULT;
    int64_t start = (int64_t)timer_ns(), r = NATIVE(SYS_NANOSLEEP, ns, 0), slept = (int64_t)timer_ns() - start;
    if (r == -EINTR && left != 0)
        write_time(left, ns > slept ? ns - slept : 0, 1);
    return r;
}

static int64_t linux_waitpid(struct interrupt_frame *f, int64_t pid, uint64_t status, uint64_t options, uint64_t rusage)
{
    static const uint8_t none[144];
    if (rusage != 0 && copy_to_user(rusage, none, sizeof(none)) < 0) // no accounting yet
        return -EFAULT;
    return pid_out(NATIVE(SYS_WAITPID, pid_in(pid), status, options & 0xB)); // WNOHANG, WUNTRACED, WCONTINUED
}

static int64_t linux_mmap(struct interrupt_frame *f, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int64_t fd, uint64_t offset)
{
    if ((flags & 3) == 3) // MAP_SHARED_VALIDATE
        flags &= ~(uint64_t)MAP_PRIVATE;
    // the others are hints here, or old and ignored on Linux too; MAP_FIXED_NOREPLACE's callers look at the address they get
    flags &= MAP_SHARED | MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS | MAP_NORESERVE | MAP_POPULATE | MAP_STACK;
    return NATIVE(SYS_MMAP, addr, len, prot & 7, flags, fd, offset);
}

static int64_t linux_close_range(struct interrupt_frame *f, uint32_t first, uint32_t last, uint64_t flags)
{
    if (first > last || (flags & ~4ULL)) // CLOSE_RANGE_CLOEXEC
        return -EINVAL;
    for (uint64_t fd = first; fd <= last && fd < (uint64_t)thread_current_process()->fd_cap; fd++)
        flags ? NATIVE(SYS_FCNTL, fd, F_SETFD, FD_CLOEXEC) : NATIVE(SYS_CLOSE, fd);
    return 0;
}

// sendmmsg, which glibc's resolver uses: struct mmsghdr is a msghdr (56 bytes) and the bytes sent
static int64_t linux_sendmmsg(struct interrupt_frame *f, int64_t fd, uint64_t msgs, uint64_t n, uint64_t flags)
{
    int64_t sent = 0;
    for (; sent < (int64_t)n && sent < 1024; sent++)
    {
        int64_t r = NATIVE(SYS_SENDMSG, fd, msgs + (uint64_t)sent * 64, flags);
        if (r >= 0 && copy_to_user(msgs + (uint64_t)sent * 64 + 56, &(uint32_t){ (uint32_t)r }, 4) < 0)
            r = -EFAULT;
        if (r < 0)
            return sent > 0 ? sent : r;
    }
    return sent;
}

// openat2: open with promises about the way there (tar and others unpacking what they don't trust). Every promise is kept by
// the strictest rule: a relative path without ".." and no symlink on it.
// shortcut: the check and the open are two lookups, so another process may swap a directory for a link in between
static int64_t linux_openat2(struct interrupt_frame *f, int64_t dir, uint64_t path, uint64_t user_how, uint64_t size)
{
    struct { uint64_t flags, mode, resolve; } how;
    struct thread_user *u = thread_user(thread_current());
    if (size != sizeof(how))
        return size < sizeof(how) ? -EINVAL : -E2BIG;
    if (copy_from_user(&how, user_how, sizeof(how)) < 0)
        return -EFAULT;
    if (how.resolve & ~0x3FULL)
        return -EINVAL;
    if (how.resolve != 0)
    {
        char raw[VFS_PATH_MAX], full[VFS_PATH_MAX], rel[VFS_PATH_MAX];
        int64_t err = copy_string_from_user(raw, path, sizeof(raw));
        u->at_fd[0] = dir;
        if (err == 0)
            err = copy_path_from_user(full, path);
        if (err == 0)
            err = vfs_abspath("/", raw, rel);
        if (err < 0)
            return err == -E2BIG ? -ENAMETOOLONG : err;
        if (raw[0] == '/')
            return -EXDEV;
        for (const char *p = raw; *p != '\0';)
        {
            const char *end = p;
            while (*end != '\0' && *end != '/')
                end++;
            if (end - p == 2 && p[0] == '.' && p[1] == '.')
                return -EXDEV;
            p = *end == '/' ? end + 1 : end;
        }
        size_t len = strlen(full), n = strcmp(rel, "/") == 0 ? 0 : strlen(rel);
        for (size_t i = len - n + 1; n > 0 && i <= len; i++) // full ends in rel: each name of it in turn
        {
            if (full[i] != '/' && full[i] != '\0')
                continue;
            char c = full[i];
            full[i] = '\0';
            struct vnode *v = vfs_lookup_link(full);
            full[i] = c;
            bool link = v != NULL && v->type == VFS_LINK;
            if (v != NULL)
                vfs_put(v);
            if (link)
                return how.resolve & 4 ? -ELOOP : -EXDEV; // RESOLVE_NO_SYMLINKS
        }
    }
    u->at_fd[0] = dir;
    return NATIVE(SYS_OPEN, path, (uint32_t)how.flags, how.mode);
}

// 0 blocks, as for /proc on Linux, where the file system has no size (and FAT, which nobody asked yet)
int64_t linux_statfs(uint64_t path, int64_t fd, uint64_t out)
{
    char name[VFS_PATH_MAX];
    struct vfs_space sp = { .block = 4096 };
    int64_t err = 0;
    AUTO_FILE struct file *f = path != 0 ? NULL : fd_get(fd);
    if (path != 0 ? (err = copy_path_from_user(name, path)) < 0 : f == NULL)
        return path != 0 ? err : -EBADF;
    struct vnode *v = path != 0 ? vfs_lookup(name) : f->vnode;
    if (path != 0 && v == NULL)
        return -ENOENT;
    if (v != NULL && v->ops->space != NULL)
        v->ops->space(v, &sp);
    if (path != 0)
        vfs_put(v);
    const struct { int64_t type, bsize, blocks, bfree, bavail, files, ffree, fsid, namelen, frsize, flags, spare[4]; } s
        = { .type = 0xEF53, .bsize = (int64_t)sp.block, .blocks = (int64_t)sp.blocks, .bfree = (int64_t)sp.free, .bavail = (int64_t)sp.free,
            .files = (int64_t)sp.files, .ffree = (int64_t)sp.files_free, .namelen = VFS_NAME_MAX, .frsize = (int64_t)sp.block };
    return copy_to_user(out, &s, sizeof(s));
}

// capabilities: root has them all, the others none
static int64_t linux_capget(uint64_t header, uint64_t out)
{
    struct { uint32_t version; int32_t pid; } h;
    if (copy_from_user(&h, header, sizeof(h)) < 0)
        return -EFAULT;
    if (h.version != 0x19980330 && h.version != 0x20071026 && h.version != 0x20080522)
        return copy_to_user(header, &(uint32_t){ 0x20080522 }, 4) < 0 ? -EFAULT : out == 0 ? 0 : -EINVAL;
    uint32_t low = thread_current_process()->cred.euid == 0 ? UINT32_MAX : 0, high = low & 0x1FF;
    uint32_t sets[6] = { low, low, 0, high, high, 0 }; // effective, permitted, inheritable
    return out == 0 ? 0 : copy_to_user(out, sets, h.version == 0x19980330 ? 12 : 24);
}

static int64_t linux_memfd(uint64_t name, uint64_t flags)
{
    char c;
    if (flags & ~0x1BULL) // MFD_CLOEXEC, MFD_ALLOW_SEALING; MFD_NOEXEC_SEAL and MFD_EXEC change nothing here
        return -EINVAL;
    if (copy_from_user(&c, name, 1) < 0)
        return -EFAULT;
    const struct cred *cred = &thread_current_process()->cred;
    struct vnode *v = tmpfs_file(cred->euid, cred->egid);
    if (!(flags & 0xA))
        tmpfs_seal(v, SEAL_SEAL);
    struct file *file = file_vnode(v, O_RDWR, "/memfd");
    return fd_install(file, flags & 1);
}

static int64_t linux_fcntl(struct interrupt_frame *f, int64_t fd, uint32_t cmd, uint64_t arg)
{
    if (cmd != 1033 && cmd != 1034) // F_ADD_SEALS, F_GET_SEALS
        return NATIVE(SYS_FCNTL, fd, cmd, arg);
    AUTO_FILE struct file *file = fd_get(fd);
    if (file == NULL)
        return -EBADF;
    if (file->vnode == NULL)
        return -EINVAL;
    if (cmd == 1033 && (file->flags & O_ACCMODE) == O_RDONLY)
        return -EPERM;
    int64_t r = tmpfs_seal(file->vnode, cmd == 1033 ? (uint32_t)arg : 0);
    return r < 0 || cmd == 1034 ? r : 0;
}

// the user's struct itimerspec, or itimerval (unit 1000): when it runs out (0: off) and how often after that
// shortcut: a CLOCK_REALTIME timer set to a point in time doesn't move when the clock is set
static int64_t read_timer(uint64_t user, int64_t unit, bool absolute, bool real, uint64_t *at, uint64_t *interval)
{
    int64_t every = read_time(user, unit), value = read_time(user + sizeof(struct timespec64), unit), now = (int64_t)timer_ns();
    if (every < 0 || value < 0)
        return every < 0 ? every : value;
    if (absolute && real)
        value = value == 0 ? 0 : value > (int64_t)rtc_realtime_ns() ? (int64_t)(value - rtc_realtime_ns() + now) : 1;
    else if (!absolute && value != 0)
        value = value > INT64_MAX - now ? INT64_MAX : value + now;
    *at = (uint64_t)value;
    *interval = (uint64_t)every;
    return 0;
}

static int64_t write_timer(uint64_t user, int64_t unit, uint64_t left, uint64_t interval)
{
    int64_t err = write_time(user, (int64_t)interval, unit);
    return err < 0 ? err : write_time(user + sizeof(struct timespec64), (int64_t)left, unit);
}

int64_t linux_timerfd_set(int64_t fd, bool absolute, uint64_t user_new, uint64_t user_old)
{
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL || !is_timerfd(f))
        return f == NULL ? -EBADF : -EINVAL;
    uint64_t at, interval, left, every;
    int64_t err = read_timer(user_new, 1, absolute, f->offset != 0, &at, &interval);
    if (err < 0)
        return err;
    timerfd_get(f, &left, &every);
    timerfd_set(f, at, interval);
    return user_old == 0 ? 0 : write_timer(user_old, 1, left, every);
}

// setitimer and timer_settime: ids and tags as in process.h, where the tag says the realtime clock
static int64_t linux_timer_set(int64_t id, int64_t unit, bool absolute, uint64_t user_new, uint64_t user_old)
{
    uint64_t at = 0, interval = 0, left, every;
    int64_t err = user_new != 0 ? read_timer(user_new, unit, absolute, id & 1, &at, &interval) : 0;
    if (err < 0 || (err = process_timer_get(id, &left, &every)) < 0 || (err = process_timer_set(id, at, interval)) < 0)
        return err;
    return user_old == 0 ? 0 : write_timer(user_old, unit, left, every);
}

static int64_t linux_timer_get(int64_t id, int64_t unit, uint64_t out)
{
    uint64_t left, every;
    int64_t err = process_timer_get(id, &left, &every);
    return err < 0 ? err : write_timer(out, unit, left, every);
}

int64_t linux_itimer(uint64_t user_new, uint64_t user_old)
{
    return user_new != 0 ? linux_timer_set(PTIMER_ITIMER, 1000, false, user_new, user_old) : linux_timer_get(PTIMER_ITIMER, 1000, user_old);
}

static int64_t linux_alarm(uint32_t seconds)
{
    uint64_t left, every;
    process_timer_get(PTIMER_ITIMER, &left, &every);
    int64_t err = process_timer_set(PTIMER_ITIMER, seconds == 0 ? 0 : timer_ns() + seconds * (uint64_t)NSEC, 0);
    return err < 0 ? err : (int64_t)((left + NSEC - 1) / NSEC);
}

static int64_t linux_timer_create(uint64_t clock, uint64_t user_event, uint64_t out)
{
    struct { uint64_t value; int32_t sig, notify; } e = { 0, SIGALRM, 0 };
    if (user_event != 0 && copy_from_user(&e, user_event, sizeof(e)) < 0)
        return -EFAULT;
    // shortcut: only SIGEV_SIGNAL and SIGEV_NONE; glibc's SIGEV_THREAD needs a signal to one thread that carries the
    // value, which signals here can't; add it when a program asks for it
    if (clock_now(clock) < 0 || e.notify < 0 || e.notify > 1 || (e.notify == 0 && e.sig <= 0))
        return -EINVAL;
    int64_t id = process_timer_new(e.notify == 1 ? 0 : e.sig, realtime(clock));
    if (id < 0)
        return id;
    int32_t id32 = (int32_t)id;
    if (copy_to_user(out, &id32, sizeof(id32)) == 0)
        return 0;
    process_timer_delete(id);
    return -EFAULT;
}

int64_t linux_timerfd_get(int64_t fd, uint64_t out)
{
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL || !is_timerfd(f))
        return f == NULL ? -EBADF : -EINVAL;
    uint64_t left, every;
    timerfd_get(f, &left, &every);
    return write_timer(out, 1, left, every);
}

int64_t linux_timerfd(uint64_t clock, uint64_t flags)
{
    if (clock_now(clock) < 0 || (flags & ~(uint64_t)(SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC)))
        return -EINVAL;
    struct file *f = timerfd_new();
    f->flags |= flags & SYS_SOCK_NONBLOCK;
    f->offset = realtime(clock); // unused by a timer otherwise: which clock TFD_TIMER_ABSTIME means
    return fd_install(f, flags & SYS_SOCK_CLOEXEC);
}

// ---- signalfd: a descriptor that reads the signals the caller blocks ----

static int64_t signalfd_read(struct file *f, void *buf, uint64_t len)
{
    if (len < 128)
        return -EINVAL;
    int64_t sig = process_sigwait(f->offset, f->flags & O_NONBLOCK ? 0 : UINT64_MAX);
    if (sig < 0)
        return sig;
    uint32_t info[32] = { (uint32_t)sig }; // struct signalfd_siginfo. shortcut: who sent it isn't kept
    memcpy(buf, info, sizeof(info));
    return sizeof(info);
}

// rt_sigtimedwait
static int64_t linux_sigwait(uint64_t user_set, uint64_t user_info, uint64_t user_time, uint64_t size)
{
    uint64_t set;
    if (size != 8)
        return -EINVAL;
    if (copy_from_user(&set, user_set, 8) < 0)
        return -EFAULT;
    int64_t ns = user_time != 0 ? read_time(user_time, 1) : -1;
    if (user_time != 0 && ns < 0)
        return ns;
    int64_t sig = process_sigwait(set << 1, (uint64_t)ns); // Linux: bit n - 1 is signal n
    int32_t info[32] = { (int32_t)sig }; // siginfo_t. shortcut: who sent it isn't kept, as in signalfd
    return sig > 0 && user_info != 0 && copy_to_user(user_info, info, sizeof(info)) < 0 ? -EFAULT : sig;
}

static int16_t signalfd_poll(struct file *f, int16_t events)
{
    return process_pending() & f->offset ? events & SYS_POLLIN : 0;
}

static const struct file_ops signalfd_ops = { .read = signalfd_read, .poll = signalfd_poll };

static int64_t linux_signalfd(int64_t fd, uint64_t user_mask, uint64_t size, uint64_t flags)
{
    uint64_t mask;
    if (size != 8 || (flags & ~(uint64_t)(SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC)))
        return -EINVAL;
    if (copy_from_user(&mask, user_mask, 8) < 0)
        return -EFAULT;
    if (fd != -1)
    {
        AUTO_FILE struct file *old = fd_get(fd);
        if (old == NULL)
            return -EBADF;
        if (old->ops != &signalfd_ops)
            return -EINVAL;
        old->offset = mask << 1;
        return fd;
    }
    struct file *f = file_alloc(&signalfd_ops, SYS_STAT_EVENTFD);
    f->offset = mask << 1; // Linux: bit n - 1 is signal n
    f->flags = flags & SYS_SOCK_NONBLOCK ? O_NONBLOCK : 0;
    thread_current_process()->signalfds = true;
    return fd_install(f, flags & SYS_SOCK_CLOEXEC);
}

static int64_t linux_waitid(uint32_t kind, int64_t id, uint64_t out, uint64_t options)
{
    if (kind > 2 || !(options & 4) || (options & ~0x100000FULL)) // P_ALL, P_PID, P_PGID; WEXITED
        return -EINVAL; // shortcut: no P_PIDFD, and no waiting for stops alone
    int status = 0;
    int64_t pid = process_waitpid(kind == 0 ? -1 : kind == 1 ? pid_in(id) : id == 0 ? 0 : -pid_in(id), &status, (int)(options & (WNOHANG | WUNTRACED | WCONTINUED | WNOWAIT)));
    if (pid < 0 || out == 0)
        return pid < 0 ? pid : 0;
    uint32_t info[32] = { 0 }; // siginfo_t; all zeros: nobody yet
    if (pid > 0)
    {
        int code = status == W_CONTINUED ? 6 : (status & 0xFF) == 0x7F ? 5 : (status & 0x7F) == 0 ? 1 : status & 0x80 ? 3 : 2; // CLD_*
        info[0] = SIGCHLD;
        info[2] = (uint32_t)code;
        info[4] = (uint32_t)pid_out(pid);
        info[6] = (uint32_t)(code == 6 ? SIGCONT : code == 2 || code == 3 ? status & 0x7F : status >> 8 & 0xFF);
    }
    return copy_to_user(out, info, sizeof(info));
}

// sendfile: from a file of a disk to anything
static int64_t linux_sendfile(int64_t out_fd, int64_t in_fd, uint64_t user_offset, uint64_t count)
{
    AUTO_FILE struct file *out = fd_get(out_fd);
    AUTO_FILE struct file *in = fd_get(in_fd);
    int64_t at, done = 0, r = 0;
    if (out == NULL || in == NULL || (out->flags & O_ACCMODE) == O_RDONLY || (in->flags & O_ACCMODE) == O_WRONLY)
        return -EBADF;
    if (in->vnode == NULL || in->vnode->type != VFS_FILE || out->ops->write == NULL)
        return -EINVAL;
    if (user_offset != 0 && copy_from_user(&at, user_offset, 8) < 0)
        return -EFAULT;
    if (user_offset == 0)
        at = (int64_t)in->offset;
    if (at < 0)
        return -EINVAL;
    const uint64_t piece = 65536;
    void *buf = kmalloc(piece);
    while (done < (int64_t)count && done < 0x7FFFF000)
    {
        int64_t n = vfs_read(in->vnode, (uint64_t)at, buf, count - (uint64_t)done < piece ? count - (uint64_t)done : piece);
        if (n <= 0)
        {
            r = n;
            break;
        }
        r = out->ops->write(out, buf, (uint64_t)n);
        if (r <= 0)
            break;
        at += r;
        done += r;
        if (r < n || signal_pending())
            break;
    }
    kfree(buf);
    epoll_used(out, SYS_POLLOUT);
    if (user_offset == 0)
        in->offset = (uint64_t)at;
    else if (copy_to_user(user_offset, &at, 8) < 0)
        return -EFAULT;
    return done > 0 ? done : r;
}

// what follows name in a comma-separated list: "" for one without a value, NULL if it isn't there
static const char *mount_option(const char *opts, const char *name)
{
    size_t len = strlen(name);
    for (const char *p = opts; p != NULL; p = (p = strchr(p, ',')) != NULL ? p + 1 : NULL)
        if (strncmp(p, name, len) == 0 && (name[len - 1] == '=' || p[len] == ',' || p[len] == '\0'))
            return p + len;
    return NULL;
}

// mount, for programs that are filesystems: type "fuse", data "fd=N,...". Nothing else is mounted by Linux programs
static int64_t linux_mount(struct interrupt_frame *f, uint64_t path, uint64_t type, uint64_t data)
{
    char name[32], opts[512];
    if (type == 0 || data == 0 || copy_string_from_user(name, type, sizeof(name)) < 0 || strncmp(name, "fuse", 4) != 0)
        return -EPERM;
    if (copy_string_from_user(opts, data, sizeof(opts)) < 0)
        return -EINVAL;
    const char *fd = mount_option(opts, "fd=");
    if (fd == NULL)
        return -EINVAL;
    int64_t n = 0;
    for (; *fd >= '0' && *fd <= '9' && n < 1 << 20; fd++)
        n = n * 10 + *fd - '0';
    return NATIVE(SYS_FUSE_MOUNT, (uint64_t)n, path, type, (mount_option(opts, "allow_other") != NULL ? SYS_FUSE_OTHERS : 0)
                  | (mount_option(opts, "default_permissions") != NULL ? SYS_FUSE_MODES : 0));
}

static int64_t linux_statx(int64_t dir, uint64_t path, uint64_t flags, uint64_t out)
{
    struct sys_stat s;
    int64_t err = empty_path(path, flags) && dir != AT_FDCWD ? stat_fd(dir, &s) : stat_path(path, !(flags & 0x100), &s);
    if (err < 0)
        return err;
    struct {
        uint32_t mask, blksize; uint64_t attributes; uint32_t nlink, uid, gid; uint16_t mode, pad; uint64_t ino, size, blocks, attributes_mask;
        struct { int64_t sec; uint32_t nsec, pad; } atime, btime, ctime, mtime;
        uint32_t rdev[2], dev[2]; uint64_t rest[14];
    } x = { .mask = 0x7FF, .blksize = 4096, .nlink = s.nlink, .uid = s.uid, .gid = s.gid, .mode = (uint16_t)(stat_type(s.type) | s.mode), .ino = s.ino, .size = s.size,
            .blocks = (s.size + 511) / 512, .atime.sec = s.atime, .ctime.sec = s.ctime, .mtime.sec = s.mtime, .dev = { s.dev >> 8 & 0xFFF, s.dev & 0xFF } };
    _Static_assert(sizeof(x) == 256, "Linux's struct statx");
    return copy_to_user(out, &x, sizeof(x));
}

// mincore. shortcut: everything is said to be in memory; it is advice, and what is in the page cache is nobody's business
static int64_t linux_mincore(uint64_t addr, uint64_t len, uint64_t out)
{
    if (addr % PAGE_SIZE != 0)
        return -EINVAL;
    for (uint64_t i = 0; i < (len + PAGE_SIZE - 1) / PAGE_SIZE; i++)
        if (copy_to_user(out + i, &(uint8_t){ 1 }, 1) < 0)
            return -EFAULT;
    return 0;
}

// a call we don't have, once each in the kernel's log
static int64_t missing(uint64_t nr)
{
    static uint64_t seen[8];
    if (nr < 512 && !(__atomic_fetch_or(&seen[nr / 64], 1ULL << nr % 64, __ATOMIC_RELAXED) >> nr % 64 & 1))
        kprintf("linux: %s wants system call %lu, which is missing\n", thread_current_process()->name, nr);
    return -ENOSYS;
}

static int64_t linux_getcwd(uint64_t buf, uint64_t size)
{
    const char *cwd = outside(thread_current_process()->cwd);
    size_t n = strlen(cwd) + 1;
    return size < n ? -ERANGE : copy_to_user(buf, cwd, n) < 0 ? -EFAULT : (int64_t)n;
}

static int64_t linux_affinity(uint64_t len, uint64_t mask)
{
    uint64_t all = sched_cpus() >= 64 ? UINT64_MAX : (1ULL << sched_cpus()) - 1;
    return len < 8 || len % 8 != 0 ? -EINVAL : copy_to_user(mask, &all, 8) < 0 ? -EFAULT : 8;
}

// seccomp's one operation there is; its flags are for threads, a log and speculation, see sys_seccomp_filter
static int64_t linux_seccomp(uint64_t op, uint64_t flags, uint64_t arg)
{
    uint32_t action;
    if (op == 1) // SECCOMP_SET_MODE_FILTER; TSYNC, LOG, SPEC_ALLOW
        return flags & ~7ULL ? -EINVAL : sys_seccomp_filter(arg);
    if (op != 2 || flags != 0) // SECCOMP_GET_ACTION_AVAIL
        return -EINVAL;
    if (copy_from_user(&action, arg, sizeof(action)) < 0)
        return -EFAULT;
    return action == SECCOMP_KILL_PROCESS || action == SECCOMP_TRAP || action == SECCOMP_ERRNO || action == SECCOMP_LOG
        || action == SECCOMP_ALLOW ? 0 : -EOPNOTSUPP;
}

// capset: who isn't root has no capabilities, so giving them up is done already, and asking for one is refused.
// shortcut: root can't give up a part of its rights, and is told so: -EPERM unless it keeps them all
static int64_t linux_capset(uint64_t user_header, uint64_t user_data)
{
    struct { uint32_t version; int32_t pid; } h;
    struct { uint32_t effective, permitted, inheritable; } d[2] = { 0 };
    if (copy_from_user(&h, user_header, sizeof(h)) < 0)
        return -EFAULT;
    if (h.version != 0x20080522 && h.version != 0x20071026)
        return -EINVAL;
    if (h.pid != 0 && pid_in(h.pid) != thread_current_process()->pid)
        return -EPERM;
    if (copy_from_user(d, user_data, sizeof(d)) < 0)
        return -EFAULT;
    const uint32_t held = current_cred()->euid == 0 ? ~0u : 0;
    if (held == 0)
        return (d[0].effective | d[0].permitted | d[0].inheritable | d[1].effective | d[1].permitted | d[1].inheritable) == 0 ? 0 : -EPERM;
    return d[0].effective == held && d[0].permitted == held ? 0 : -EPERM;
}

static int64_t linux_prctl(struct interrupt_frame *f, uint64_t op, uint64_t a2, uint64_t a3)
{
    char name[16] = "";
    switch (op)
    {
        case 3: // PR_GET_DUMPABLE
            return !thread_current_process()->secure;
        case 4: // PR_SET_DUMPABLE: 0 closes the process to others of its user (ptrace, /proc/PID/mem) until it runs another program
            if (a2 > 1)
                return -EINVAL;
            thread_current_process()->secure = a2 == 0;
            return 0;
        case 15: // PR_SET_NAME: threads have no names of their own
            return 0;
        case 16: // PR_GET_NAME
        {
            const char *base = strrchr(thread_current_process()->name, '/');
            base = base != NULL ? base + 1 : thread_current_process()->name;
            size_t n = strlen(base);
            memcpy(name, base, n < 15 ? n : 15);
            return copy_to_user(a2, name, sizeof(name));
        }
        case 21: // PR_GET_SECCOMP
            return thread_current_process()->filter != NULL ? 2 : 0;
        case 22: // PR_SET_SECCOMP: SECCOMP_MODE_FILTER
            return a2 == 2 ? linux_seccomp(1, 0, a3) : -EINVAL;
        case 38: // PR_SET_NO_NEW_PRIVS
            return a2 == 1 ? NATIVE(SYS_NO_NEW_PRIVS) : -EINVAL;
        case 39: // PR_GET_NO_NEW_PRIVS
            return thread_current_process()->no_new_privs;
        default:
            return -EINVAL;
    }
}

bool linux_restartable(uint64_t nr)
{
    switch (nr)
    {
        case 0: case 1: case 2: case 16: case 17: case 18: case 19: case 20: case 43: case 44: case 45: case 46: case 47:
        case 61: case 72: case 73: case 257: case 288:
            return true;
        default:
            return false;
    }
}

int64_t syscall_linux(struct interrupt_frame *f)
{
    uint64_t a[6];
    frame_args(f, a);
    return linux_call(f, f->FRAME_NR, a[0], a[1], a[2], a[3], a[4], a[5]);
}

int64_t linux_call(struct interrupt_frame *f, uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    int64_t fd = (int32_t)a1; // C's int: the upper half of the register is anything
    struct thread_user *u = thread_user(thread_current());
    int64_t err, ms;
    u->at_fd[0] = u->at_fd[1] = AT_FDCWD;
    #define AT(dir) (u->at_fd[0] = (int32_t)(dir))
    #define AT2(dir) (u->at_fd[1] = (int32_t)(dir))

    switch (nr)
    {
        case 0:   return NATIVE(SYS_READ, fd, a2, a3);
        case 1:   return NATIVE(SYS_WRITE, fd, a2, a3);
        case 2:   return NATIVE(SYS_OPEN, a1, (uint32_t)a2, a3);
        case 3:   return NATIVE(SYS_CLOSE, fd);
        case 4:   return linux_stat(a1, a2, true);
        case 5:   return linux_fstat(fd, a2);
        case 6:   return linux_stat(a1, a2, false);
        case 7:   return NATIVE(SYS_POLL, a1, (uint32_t)a2, a3);
        case 8:   return NATIVE(SYS_SEEK, fd, a2, a3);
        case 9:   return linux_mmap(f, a1, a2, a3, a4, (int32_t)a5, a6);
        case 10:  return NATIVE(SYS_MPROTECT, a1, a2, a3);
        case 11:  return NATIVE(SYS_MUNMAP, a1, a2);
        case 12:  return NATIVE(SYS_BRK, a1);
        case 13:  return linux_sigaction((int32_t)a1, a2, a3, a4);
        case 14:  return linux_sigprocmask((int32_t)a1, a2, a3, a4);
        case 15:  return NATIVE(SYS_SIGRETURN);
        case 16:  return linux_ioctl(f, fd, (uint32_t)a2, a3);
        case 17:  return NATIVE(SYS_PREAD, fd, a2, a3, a4);
        case 18:  return NATIVE(SYS_PWRITE, fd, a2, a3, a4);
        case 19:  return linux_iov(f, fd, a2, a3, -1, false);
        case 20:  return linux_writev(f, fd, a2, a3);
        case 21:  return NATIVE(SYS_ACCESS, a1, (uint32_t)a2);
        case 22:  return NATIVE(SYS_PIPE, a1, 0);
        case 23:  return !read_timeout(a5, 1000, &ms, &err) ? err : linux_select((uint32_t)a1, (uint64_t[]){ a2, a3, a4 }, ms);
        case 24:  return NATIVE(SYS_NANOSLEEP, 0, 0);
        case 25:  return -ENOMEM; // mremap: realloc copies instead
        case 26:  return uspace_msync(&thread_current_process()->mem, a1, a2); // msync
        case 27:  return linux_mincore(a1, a2, a3);
        case 28:  return a3 == 4 || a3 == 8 ? uspace_discard(&thread_current_process()->mem, a1, a2) : 0; // madvise: MADV_DONTNEED, MADV_FREE; the rest are hints
        case 40:  return linux_sendfile(fd, (int32_t)a2, a3, a4);
        case 29:  return NATIVE(SYS_SHMGET, a1, a2, a3);
        case 30:  return NATIVE(SYS_SHMAT, (int32_t)a1, a2, a3);
        case 31:  // shmctl
        {
            struct sys_shmid_ds d = { 0 };
            if ((int32_t)a2 == IPC_RMID)
                return NATIVE(SYS_SHMCTL, (int32_t)a1, IPC_RMID, 0);
            int64_t err = (int32_t)a2 == IPC_STAT ? sysvshm_ctl((int32_t)a1, IPC_STAT, &d) : -EINVAL;
            const struct { int32_t key; uint32_t ids[4], mode; uint16_t seq, pad0; uint32_t pad1; uint64_t pad2[2], segsz; int64_t times[3];
                           int32_t cpid, lpid; uint64_t nattch, pad3[2]; } l
                = { .key = d.key, .ids = { d.uid, d.gid, d.cuid, d.cgid }, .mode = d.mode, .seq = (uint16_t)d.seq, .segsz = d.segsz,
                    .times = { d.atime, d.dtime, d.ctime }, .cpid = d.cpid, .lpid = d.lpid, .nattch = d.nattch };
            _Static_assert(sizeof(l) == 112, "Linux's struct shmid_ds");
            return err < 0 ? err : copy_to_user(a3, &l, sizeof(l));
        }
        case 67:  return NATIVE(SYS_SHMDT, a1);
        case 32:  return NATIVE(SYS_DUP, fd);
        case 33:  return NATIVE(SYS_DUP2, fd, (int32_t)a2, 0);
        case 34:  return NATIVE(SYS_NANOSLEEP, UINT64_MAX, 0);
        case 35:  return linux_sleep(f, 1, false, a1, a2);
        // shortcut: no ITIMER_VIRTUAL or ITIMER_PROF, which count processor time (profilers want them)
        case 36:  return a1 != 0 ? -EINVAL : linux_timer_get(PTIMER_ITIMER, 1000, a2);
        case 37:  return linux_alarm((uint32_t)a1);
        case 38:  return a1 != 0 ? -EINVAL : linux_timer_set(PTIMER_ITIMER, 1000, false, a2, a3);
        case 39:  return pid_out(NATIVE(SYS_GETPID));
        case 41:  return NATIVE(SYS_SOCKET, (int32_t)a1, (uint32_t)a2, (int32_t)a3);
        case 42:  return NATIVE(SYS_CONNECT, fd, a2, (uint32_t)a3);
        case 43:  return NATIVE(SYS_ACCEPT, fd, a2, a3);
        case 44:  return NATIVE(SYS_SENDTO, fd, a2, a3, (uint32_t)a4, a5, (uint32_t)a6);
        case 45:  return NATIVE(SYS_RECVFROM, fd, a2, a3, (uint32_t)a4, a5, a6);
        case 46:  return NATIVE(SYS_SENDMSG, fd, a2, (uint32_t)a3);
        case 47:  return NATIVE(SYS_RECVMSG, fd, a2, (uint32_t)a3);
        case 48:  return NATIVE(SYS_SHUTDOWN, fd, (int32_t)a2);
        case 49:  return NATIVE(SYS_BIND, fd, a2, (uint32_t)a3);
        case 50:  return NATIVE(SYS_LISTEN, fd, (int32_t)a2);
        case 51:  return NATIVE(SYS_GETSOCKNAME, fd, a2, a3);
        case 52:  return NATIVE(SYS_GETPEERNAME, fd, a2, a3);
        case 53:  return NATIVE(SYS_SOCKETPAIR, (int32_t)a1, (uint32_t)a2, (int32_t)a3, a4);
        case 54:  return NATIVE(SYS_SETSOCKOPT, fd, (int32_t)a2, (int32_t)a3, a4, (uint32_t)a5);
        case 55:  return NATIVE(SYS_GETSOCKOPT, fd, (int32_t)a2, (int32_t)a3, a4, a5);
        case 56:  return linux_clone(f, a1, a2, a3, a4, a5);
        case 57: case 58: return pid_out(process_fork(f, 0, 0, nr == 58 ? FORK_VFORK : 0));
        case 59:  return NATIVE(SYS_EXECVE, a1, a2, a3);
        case 60: // exit: this thread
            if (u->clear_tid != 0 && copy_to_user(u->clear_tid, &(int32_t){ 0 }, 4) == 0)
                NATIVE(SYS_FUTEX, u->clear_tid, SYS_FUTEX_WAKE, UINT32_MAX); // pthread_join waits here
            process_thread_exit(W_EXITCODE(a1 & 0xFF));
        case 61:  return linux_waitpid(f, (int32_t)a1, a2, a3, a4);
        case 62:  return NATIVE(SYS_KILL, pid_in((int32_t)a1), (int32_t)a2);
        case 63:  return linux_uname(a1);
        case 72:  return linux_fcntl(f, fd, (uint32_t)a2, a3);
        case 73:  return NATIVE(SYS_FLOCK, fd, (uint32_t)a2);
        case 74: case 75: return (err = NATIVE(SYS_FCNTL, fd, F_GETFD)) < 0 ? err : NATIVE(SYS_SYNC); // fsync, fdatasync
        case 77:  return NATIVE(SYS_FTRUNCATE, fd, a2);
        case 79:  return linux_getcwd(a1, a2);
        case 80:  return NATIVE(SYS_CHDIR, a1);
        case 81:  AT(a1); return NATIVE(SYS_CHDIR, 0); // fchdir; no path: the descriptor's own
        case 82:  return NATIVE(SYS_RENAME, a1, a2);
        case 83:  return NATIVE(SYS_MKDIR, a1, a2);
        case 84:  return NATIVE(SYS_UNLINK, a1, AT_REMOVEDIR);
        case 85:  return NATIVE(SYS_OPEN, a1, O_WRONLY | O_CREAT | O_TRUNC, a2);
        case 86:  return NATIVE(SYS_LINK, a1, a2);
        case 87:  return NATIVE(SYS_UNLINK, a1, 0);
        case 88:  return NATIVE(SYS_SYMLINK, a1, a2);
        case 89:  return linux_readlink(f, a1, a2, a3);
        case 90:  return NATIVE(SYS_CHMOD, a1, a2);
        case 91:  AT(a1); return NATIVE(SYS_CHMOD, 0, a2);
        case 92: case 94: return NATIVE(SYS_CHOWN, a1, (uint32_t)a2, (uint32_t)a3);
        case 93:  AT(a1); return NATIVE(SYS_CHOWN, 0, (uint32_t)a2, (uint32_t)a3);
        case 95:  return NATIVE(SYS_UMASK, a1);
        case 96:  return a1 == 0 ? 0 : write_time(a1, clock_now(0), 1000);
        case 97:  return linux_rlimit(f, a1, 0, a2);
        case 160: return linux_rlimit(f, a1, a2, 0);
        case 302: return a1 != 0 && pid_in((int32_t)a1) != thread_current_process()->pid ? -ESRCH : linux_rlimit(f, a2, a3, a4);
        case 98:  { static const uint8_t none[144]; return copy_to_user(a2, none, sizeof(none)); }
        case 99:  return linux_sysinfo(a1);
        case 100: { static const uint8_t none[32]; return a1 != 0 && copy_to_user(a1, none, 32) < 0 ? -EFAULT : (int64_t)(timer_ns() / 10000000); }
        case 102: return NATIVE(SYS_GETUID);
        case 104: return NATIVE(SYS_GETGID);
        case 105: return NATIVE(SYS_SETUID, (uint32_t)a1);
        case 106: return NATIVE(SYS_SETGID, (uint32_t)a1);
        case 107: return NATIVE(SYS_GETEUID);
        case 108: return NATIVE(SYS_GETEGID);
        case 109: return NATIVE(SYS_SETPGID, pid_in((int32_t)a1), pid_in((int32_t)a2));
        case 110: return pid_out(NATIVE(SYS_GETPPID));
        case 111: return pid_out(NATIVE(SYS_GETPGID, 0));
        case 112: return pid_out(NATIVE(SYS_SETSID));
        case 113: case 114: return linux_setres(f, (uint32_t)a1, (uint32_t)a2, UINT32_MAX, nr == 114);
        case 115: return NATIVE(SYS_GETGROUPS, (uint32_t)a1, a2);
        case 116: return NATIVE(SYS_SETGROUPS, a1, a2);
        case 117: case 119: return linux_setres(f, (uint32_t)a1, (uint32_t)a2, (uint32_t)a3, nr == 119);
        case 118: case 120: return linux_getres(a1, a2, a3, nr == 120);
        case 121: return pid_out(NATIVE(SYS_GETPGID, pid_in((int32_t)a1)));
        case 122: return NATIVE(SYS_GETEUID); // setfsuid, setfsgid: files are always judged by the effective ids
        case 123: return NATIVE(SYS_GETEGID);
        case 124: return pid_out(NATIVE(SYS_GETSID, pid_in((int32_t)a1)));
        case 125: return linux_capget(a1, a2);
        case 126: return linux_capset(a1, a2);
        case 128: return linux_sigwait(a1, a2, a3, a4);
        case 130: return (err = call_mask(a1, a2)) < 0 ? err : NATIVE(SYS_NANOSLEEP, UINT64_MAX, 0); // rt_sigsuspend
        case 131: return sys_sigaltstack(a1, a2, f->FRAME_SP);
        case 137: return a1 == 0 ? -EFAULT : linux_statfs(a1, 0, a2);
        case 138: return linux_statfs(0, fd, a2);
        case 149: case 325: return NATIVE(SYS_MLOCK, a1, a2, 1); // mlock, mlock2
        case 150: return NATIVE(SYS_MLOCK, a1, a2, 0);
        case 151: return NATIVE(SYS_MLOCK, a1 & 3, 0, 2); // mlockall
        case 152: return NATIVE(SYS_MLOCK, 0, 0, 2);
        case 157: return linux_prctl(f, a1, a2, a3);
        case 158: // arch_prctl
            if (a1 == 0x1002) // ARCH_SET_FS
                return NATIVE(SYS_SET_FS_BASE, a2);
            return a1 == 0x1003 ? copy_to_user(a2, &(uint64_t){ thread_fs_base() }, 8) : -EINVAL;
        case 161: return sys_chroot(a1);
        case 162: return NATIVE(SYS_SYNC);
        case 165: return linux_mount(f, a2, a3, a5);
        case 166: return NATIVE(SYS_UMOUNT, a1); // umount2
        case 186: return pid_out(NATIVE(SYS_GETTID));
        case 188: case 189: return NATIVE(SYS_SETXATTR, a1, -1, a2, a3, a4, (a5 & 3) | (nr == 189 ? 0x100 : 0)); // setxattr, lsetxattr
        case 190: return NATIVE(SYS_SETXATTR, 0, fd, a2, a3, a4, a5 & 3);
        case 191: case 192: return NATIVE(SYS_GETXATTR, a1, -1, a2, a3, a4, nr == 192 ? 0x100 : 0);
        case 193: return NATIVE(SYS_GETXATTR, 0, fd, a2, a3, a4, 0);
        case 194: case 195: return NATIVE(SYS_GETXATTR, a1, -1, 0, a2, a3, nr == 195 ? 0x100 : 0); // listxattr, llistxattr
        case 196: return NATIVE(SYS_GETXATTR, 0, fd, 0, a2, a3, 0);
        case 197: case 198: return NATIVE(SYS_SETXATTR, a1, -1, a2, 0, 0, nr == 198 ? 0x300 : 0x200); // removexattr
        case 199: return NATIVE(SYS_SETXATTR, 0, fd, a2, 0, 0, 0x200);
        case 200: return NATIVE(SYS_TGKILL, thread_current_process()->pid, pid_in((int32_t)a1), (int32_t)a2);
        case 201: { int64_t s = clock_now(0) / NSEC; return a1 != 0 && copy_to_user(a1, &s, 8) < 0 ? -EFAULT : s; }
        case 202: return linux_futex(f, a1, (uint32_t)a2, (uint32_t)a3, a4, (uint32_t)a6);
        // every thread is SCHED_OTHER: real-time classes are refused, as Linux refuses them to a user
        case 140: return 20; // getpriority: nice 0
        case 141: case 145: return 0; // setpriority: advice; sched_getscheduler: SCHED_OTHER
        case 142: return 0; // sched_setparam
        case 144: return a2 == 0 ? 0 : -EPERM; // sched_setscheduler
        case 143: { int32_t none = 0; return copy_to_user(a2, &none, sizeof(none)); } // sched_getparam
        case 146: case 147: return 0; // sched_get_priority_max, _min
        case 203: return 0; // sched_setaffinity: advice
        case 204: return linux_affinity(a2, a3);
        case 213: return (int32_t)a1 <= 0 ? -EINVAL : NATIVE(SYS_EPOLL_CREATE, 0);
        case 217: return linux_getdents(fd, a2, (uint32_t)a3);
        case 218: u->clear_tid = a1; return pid_out(NATIVE(SYS_GETTID)); // set_tid_address
        case 221: return 0; // fadvise64: advice
        case 222: return linux_timer_create(a1, a2, a3);
        case 223: return (int32_t)a1 <= 1 || a3 == 0 ? -EINVAL : linux_timer_set((int32_t)a1, 1, a2 & 1, a3, a4);
        case 224: return (int32_t)a1 <= 1 ? -EINVAL : linux_timer_get((int32_t)a1, 1, a2);
        case 225: return 0; // timer_getoverrun: not counted
        case 226: return process_timer_delete((int32_t)a1);
        case 227: return (err = read_time(a2, 1)) < 0 ? err : NATIVE(SYS_CLOCK_SET, a1, err);
        case 228: return (err = clock_now(a1)) < 0 ? err : write_time(a2, err, 1);
        case 229: return a1 > 9 ? -EINVAL : a2 == 0 ? 0 : write_time(a2, 1, 1);
        case 230: return linux_sleep(f, a1, a2 & 1, a3, a4);
        case 231: process_exit(W_EXITCODE(a1 & 0xFF)); // exit_group
        case 232: return NATIVE(SYS_EPOLL_WAIT, fd, a2, (int32_t)a3, (int32_t)a4);
        case 233: return NATIVE(SYS_EPOLL_CTL, fd, (int32_t)a2, (int32_t)a3, a4);
        case 234: return NATIVE(SYS_TGKILL, pid_in((int32_t)a1), pid_in((int32_t)a2), (int32_t)a3);
        case 253: return NATIVE(SYS_INOTIFY_INIT, 0);
        case 254: return NATIVE(SYS_INOTIFY_ADD, fd, a2, (uint32_t)a3);
        case 255: return NATIVE(SYS_INOTIFY_RM, fd, (int32_t)a2);
        case 257: AT(a1); return NATIVE(SYS_OPEN, a2, (uint32_t)a3, a4);
        case 258: AT(a1); return NATIVE(SYS_MKDIR, a2, a3);
        case 260: AT(a1); return NATIVE(SYS_CHOWN, empty_path(a2, a5) ? 0 : a2, (uint32_t)a3, (uint32_t)a4);
        case 262: // newfstatat
            if (empty_path(a2, a4) && fd != AT_FDCWD)
                return linux_fstat(fd, a3);
            AT(a1);
            return linux_stat(a2, a3, !(a4 & 0x100)); // AT_SYMLINK_NOFOLLOW
        case 263: AT(a1); return NATIVE(SYS_UNLINK, a2, (uint32_t)a3);
        case 264: case 316: // renameat, renameat2
            if (nr == 316 && (uint32_t)a5 != 0)
                return -EINVAL;
            AT(a1); AT2(a3);
            return NATIVE(SYS_RENAME, a2, a4);
        case 265: AT(a1); AT2(a3); return NATIVE(SYS_LINK, a2, a4);
        case 266: AT(a2); return NATIVE(SYS_SYMLINK, a1, a3);
        case 267: AT(a1); return linux_readlink(f, a2, a3, (uint32_t)a4);
        case 268: AT(a1); return NATIVE(SYS_CHMOD, a2, a3);
        case 269: case 439: AT(a1); return NATIVE(SYS_ACCESS, a2, (uint32_t)a3);
        case 270: // pselect6
        {
            uint64_t sig[2] = { 0, 0 };
            if (a6 != 0 && copy_from_user(sig, a6, sizeof(sig)) < 0)
                return -EFAULT;
            if (!read_timeout(a5, 1, &ms, &err) || (err = call_mask(sig[0], sig[1])) < 0)
                return err;
            return linux_select((uint32_t)a1, (uint64_t[]){ a2, a3, a4 }, ms);
        }
        case 271: // ppoll
            return !read_timeout(a3, 1, &ms, &err) || (err = call_mask(a4, a5)) < 0 ? err
                 : NATIVE(SYS_POLL, a1, (uint32_t)a2, ms > INT32_MAX ? INT32_MAX : ms);
        case 273: return 0; // set_robust_list. shortcut: a lock whose owner died stays locked
        case 280: AT(a1); return linux_utimens(f, a2, a3);
        case 281: return (err = call_mask(a5, a6)) < 0 ? err : NATIVE(SYS_EPOLL_WAIT, fd, a2, (int32_t)a3, (int32_t)a4);
        case 283: return linux_timerfd(a1, (uint32_t)a2);
        case 286: return linux_timerfd_set(fd, a2 & 1, a3, a4);
        case 287: return linux_timerfd_get(fd, a2);
        case 247: return linux_waitid((uint32_t)a1, (int32_t)a2, a3, (uint32_t)a4);
        case 251: case 252: case 306: return nr == 306 ? NATIVE(SYS_SYNC) : 0; // ioprio_set, ioprio_get; syncfs
        case 282: case 289: return linux_signalfd(fd, a2, a3, nr == 289 ? (uint32_t)a4 : 0);
        case 285: return -EOPNOTSUPP; // fallocate: the C library writes zeros instead
        case 319: return linux_memfd(a1, (uint32_t)a2);
        case 284: return NATIVE(SYS_EVENTFD, (uint32_t)a1, 0);
        case 288: return NATIVE(SYS_ACCEPT4, fd, a2, a3, (uint32_t)a4);
        case 290: return NATIVE(SYS_EVENTFD, (uint32_t)a1, (uint32_t)a2);
        case 291: return NATIVE(SYS_EPOLL_CREATE, (uint32_t)a1);
        case 292: return fd == (int32_t)a2 ? -EINVAL : NATIVE(SYS_DUP2, fd, (int32_t)a2, (uint32_t)a3);
        case 293: return NATIVE(SYS_PIPE, a1, (uint32_t)a2);
        case 294: return NATIVE(SYS_INOTIFY_INIT, (uint32_t)a1);
        case 295: case 296: return (int64_t)a4 < 0 ? -EINVAL : linux_iov(f, fd, a2, a3, (int64_t)a4, nr == 296);
        case 307: return linux_sendmmsg(f, fd, a2, (uint32_t)a3, (uint32_t)a4);
        case 309: // getcpu
            return a1 != 0 && copy_to_user(a1, &(uint32_t){ this_cpu()->id }, 4) < 0 ? -EFAULT : a2 != 0 ? copy_to_user(a2, &(uint32_t){ 0 }, 4) : 0;
        case 317: return linux_seccomp((uint32_t)a1, (uint32_t)a2, a3);
        case 318: return NATIVE(SYS_GETRANDOM, a1, a2);
        case 327: case 328: // preadv2, pwritev2
            return (uint32_t)a6 != 0 ? -EOPNOTSUPP : linux_iov(f, fd, a2, a3, (int64_t)a4 == -1 ? -1 : (int64_t)a4, nr == 328);
        case 332: AT(a1); return linux_statx(fd, a2, a3, a5);
        case 452: // fchmodat2
        {
            struct sys_stat st;
            AT(a1);
            if ((a4 & 0x100) && stat_path(a2, false, &st) == 0 && st.type == SYS_STAT_LINK)
                return -EOPNOTSUPP;
            AT(a1);
            return NATIVE(SYS_CHMOD, empty_path(a2, a4) ? 0 : a2, a3);
        }
        case 437: return linux_openat2(f, fd, a2, a3, a4);
        case 436: return linux_close_range(f, (uint32_t)a1, (uint32_t)a2, (uint32_t)a3);
        case 326: case 334: case 424: case 434: case 435: // copy_file_range, rseq, pidfd_send_signal, pidfd_open, clone3: C libraries know what to do without
            return -ENOSYS;
        default:  return missing(nr);
    }
}
