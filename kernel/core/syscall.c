#include <stdint.h>
#include "core/syscall_impl.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/group.h"
#include "core/sched.h"
#include "core/seccomp.h"
#include "drivers/efi.h"
#include "arch/kvm.h"
#include "arch/cpu.h"
#include "arch/frame.h"
#include "arch/trap.h"
#include "drivers/acpi.h"
#include "drivers/block.h"
#include "drivers/rtc.h"
#include "drivers/timer.h"
#include "drivers/tty.h"
#include "fs/devfs.h"
#include "fs/file.h"
#include "fs/fuse.h"
#include "fs/pcache.h"
#include "fs/pipe.h"
#include "fs/shm.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "net/socket.h"
#include "fs/epoll.h"
#include "fs/ext2.h"
#include "fs/inotify.h"
#include "net/unix.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/uspace.h"
#include "mm/swap.h"
#include "mm/vmm.h"
#include "fs/rlock.h"
#include "fs/sysvshm.h"

#define PATH_MAX VFS_PATH_MAX

_Static_assert(SYS_STAT_FILE == VFS_FILE && SYS_STAT_DIR == VFS_DIR, "dirent types are passed through");
_Static_assert(sizeof(((struct sys_dirent *)0)->name) == VFS_NAME_MAX + 1, "dirent names are passed through");

// ---- user memory ----

// Copies a NUL-terminated user string into dst (size bytes): 0, or -EFAULT / -E2BIG.
int64_t copy_string_from_user(char *dst, uint64_t src, size_t size)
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

// Copies a user path and makes it absolute and canonical (vfs_abspath): 0 or -errno.
// M38b: a canonical path inside the process's root -> the path in the whole tree
// vfs.c keeps links inside the root. shortcut: a VEL OS program's directories opened before pivot_root don't work any more
static int64_t under_root(char path[PATH_MAX])
{
    const char *root = thread_current_process()->root;
    if (root[0] == '\0')
        return 0;
    size_t rl = strlen(root), pl = strlen(path);
    if (rl + pl >= PATH_MAX)
        return -ENAMETOOLONG;
    if (strcmp(path, "/") == 0)
        path[pl = 0] = 0; // "/" is the root itself
    memmove(path + rl, path, pl + 1);
    memcpy(path, root, rl);
    return 0;
}

// the reverse, for paths the process reads back (the working directory, an fd's path)
const char *inside_root(const char *path)
{
    const char *root = thread_current_process()->root;
    size_t rl = strlen(root);
    if (rl == 0 || strncmp(path, root, rl) != 0 || (path[rl] != '/' && path[rl] != '\0'))
        return path;
    return path[rl] == '\0' ? "/" : path + rl;
}

int64_t copy_path_from_user(char *path, uint64_t user)
{
    char raw[PATH_MAX] = "";
    struct process *p = thread_current_process();
    struct thread_user *u = thread_user(thread_current());
    int64_t at = p->mem.linux_abi ? u->at_fd[0] : AT_FDCWD;
    u->at_fd[0] = u->at_fd[1]; // a call's second path has its own directory
    int64_t err = user == 0 && at >= 0 ? 0 : copy_string_from_user(raw, user, sizeof(raw));
    if (err < 0)
        return err == -E2BIG ? -ENAMETOOLONG : err;
    if (at >= 0 && raw[0] != '/' && (user == 0 || raw[0] != '\0'))
    {
        AUTO_FILE struct file *f = fd_get(at);
        if (f == NULL)
            return -EBADF;
        if (f->path == NULL || (user != 0 && f->type != SYS_STAT_DIR))
            return user == 0 ? -EINVAL : -ENOTDIR;
        if (p->root[0] != '\0' && inside_root(f->path) == f->path)
        {
            // opened before the process's chroot: still good for what is below it, as on Linux, but not for the way up
            size_t n = strcmp(f->path, "/") == 0 ? 0 : strlen(f->path);
            err = vfs_abspath(f->path, user == 0 ? "." : raw, path);
            return err < 0 ? err : strncmp(path, f->path, n) != 0 || (path[n] != '/' && path[n] != '\0') ? -ENOENT : 0;
        }
        err = vfs_abspath(inside_root(f->path), user == 0 ? "." : raw, path);
    }
    else
        err = vfs_abspath(p->cwd, raw, path);
    if (err == 0)
        err = under_root(path);
    if (err == 0 && p->mem.linux_abi)
        linux_path(path, strlen(p->root));
    return err;
}

// Copies a user string array (NULL-terminated pointers; a NULL array means empty) into
// strs, with the strings in buf (*used of ARGS_MAX_BYTES taken so far).
static int64_t copy_strings_from_user(char *strs[ARGS_MAX + 1], char *buf, size_t *used, uint64_t user_array)
{
    size_t n = 0;

    for (; user_array != 0; n++)
    {
        const size_t word = thread_current_process()->mem.compat ? 4 : 8;
        uint64_t slot = user_array + n * word;
        if (slot < user_array || !user_readable(slot, word))
            return -EFAULT;

        uint64_t str = 0;
        user_access_begin();
        memcpy(&str, (const void *)slot, word); // the array may be misaligned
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

int64_t copy_from_user(void *dst, uint64_t src, size_t len)
{
    if (!user_readable(src, len))
        return -EFAULT;
    return user_copy(dst, (const void *)src, len); // -EFAULT too if a page went away since the check
}

int64_t copy_to_user(uint64_t dst, const void *src, size_t len)
{
    if (!user_writable(dst, len))
        return -EFAULT;
    return user_copy((void *)dst, src, len);
}

// ---- file descriptors ----

// The file at fd with a reference of the caller's (drop it with file_unref, or declare it AUTO_FILE): a
// close, dup2 or exec on another thread then cannot free it under a read that is asleep (M30a).
struct file *fd_get(int64_t fd)
{
    struct process *p = thread_current_process();
    uint64_t flags = spin_lock_irqsave(&p->fd_lock);
    struct file *f = fd < 0 || fd >= p->fd_cap ? NULL : p->fds[fd];
    if (f != NULL)
        file_ref(f);
    spin_unlock_irqrestore(&p->fd_lock, flags);
    return f;
}

// puts f (which it takes over) at fd, closing what was there; the old one, or NULL
static struct file *fd_swap(int64_t fd, struct file *f, bool cloexec)
{
    struct process *p = thread_current_process();
    if (f != NULL)
        process_fds_grow(p, fd);
    uint64_t flags = spin_lock_irqsave(&p->fd_lock);
    if (fd >= p->fd_cap) // nothing was there
    {
        spin_unlock_irqrestore(&p->fd_lock, flags);
        return NULL;
    }
    if (f == NULL && fd < p->fd_free)
        p->fd_free = fd;
    struct file *old = p->fds[fd];
    p->fds[fd] = f;
    CLOEXEC_SET(p, fd, cloexec && f != NULL);
    spin_unlock_irqrestore(&p->fd_lock, flags);
    return old;
}

// a descriptor of the process closed: POSIX drops the process's record locks on that file
static void fd_closed(struct file *old)
{
    if (old->vnode != NULL)
        rlock_release(old->vnode->dev, old->vnode->ino, thread_current_process()->pid, false);
    file_unref(old);
}

static void fd_set(int64_t fd, struct file *f, bool cloexec)
{
    struct file *old = fd_swap(fd, f, cloexec);
    if (old != NULL)
        fd_closed(old);
}

// lowest free fd at or above min for f, which it takes over; -EMFILE (and f closed) if there is none
static int64_t fd_install_from(struct file *f, bool cloexec, int64_t min)
{
    struct process *p = thread_current_process();
    int64_t fd = min;
    for (;;)
    {
        uint64_t flags = spin_lock_irqsave(&p->fd_lock);
        for (fd = fd > p->fd_free ? fd : p->fd_free; fd < (int64_t)p->nofile[0] && fd < p->fd_cap; fd++)
            if (p->fds[fd] == NULL)
            {
                p->fds[fd] = f;
                CLOEXEC_SET(p, fd, cloexec);
                if (min <= p->fd_free)
                    p->fd_free = fd + 1;
                spin_unlock_irqrestore(&p->fd_lock, flags);
                return fd;
            }
        spin_unlock_irqrestore(&p->fd_lock, flags);
        if (fd >= (int64_t)p->nofile[0])
            break;
        process_fds_grow(p, fd);
    }
    file_unref(f);
    return -EMFILE;
}

int64_t fd_install(struct file *f, bool cloexec)
{
    return fd_install_from(f, cloexec, 0);
}

static int64_t sys_read(int64_t fd, uint64_t buf, uint64_t len)
{
    AUTO_FILE struct file *f = fd_get(fd);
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
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (!user_readable(buf, len))
        return -EFAULT;
    user_access_begin(); // the file reads straight from the user's buffer
    int64_t n = f->ops->write(f, (const void *)buf, len);
    user_access_end();
    return n;
}

// pread and pwrite: at offset, without moving the file's own
static int64_t sys_pread_pwrite(int64_t fd, uint64_t buf, uint64_t len, int64_t offset, bool write)
{
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (f->vnode == NULL)
        return -ESPIPE;
    if (f->type != SYS_STAT_FILE && f->type != SYS_STAT_BLK)
        return f->type == SYS_STAT_DIR ? -EISDIR : -EINVAL;
    if (offset < 0)
        return -EINVAL;
    if ((f->flags & O_ACCMODE) == (write ? O_RDONLY : O_WRONLY))
        return -EBADF;
    if (write ? !user_readable(buf, len) : !user_writable(buf, len))
        return -EFAULT;

    user_access_begin();
    int64_t n = f->type == SYS_STAT_BLK ? devfs_disk_io(f, (uint64_t)offset, (void *)buf, len, write)
              : write ? vfs_write(f->vnode, offset, (const void *)buf, len)
                      : vfs_read(f->vnode, offset, (void *)buf, len);
    user_access_end();
    return n;
}

static int64_t sys_open(uint64_t user_path, uint64_t flags, uint64_t mode)
{
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    if (err < 0)
        return err;

    struct file *f = file_open(path, flags, mode & 07777 & ~thread_current_process()->umask, &err);
    return f != NULL ? fd_install(f, flags & O_CLOEXEC) : err;
}

static int64_t sys_fdpath(int64_t fd, uint64_t buf, uint64_t size)
{
    struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    int64_t r = -ENOTDIR;
    if (f->path != NULL)
    {
        const char *path = inside_root(f->path);
        uint64_t n = strlen(path) + 1;
        r = n > size ? -ERANGE : copy_to_user(buf, path, n) < 0 ? -EFAULT : (int64_t)n - 1;
    }
    file_unref(f);
    return r;
}

static int64_t sys_close(int64_t fd)
{
    if (fd < 0)
        return -EBADF;
    struct file *old = fd_swap(fd, NULL, false);
    if (old == NULL)
        return -EBADF;
    fd_closed(old);
    return 0;
}

static int64_t sys_pipe(uint64_t user_fds, uint64_t flags)
{
    if (flags & ~(uint64_t)(O_CLOEXEC | O_NONBLOCK))
        return -EINVAL;
    if (!user_writable(user_fds, 2 * sizeof(int)))
        return -EFAULT;

    struct file *r, *w;
    pipe_create(&r, &w);
    r->flags |= flags & O_NONBLOCK;
    w->flags |= flags & O_NONBLOCK;

    int64_t rfd = fd_install(r, flags & O_CLOEXEC);
    if (rfd < 0)
    {
        file_unref(w);
        return rfd;
    }
    int64_t wfd = fd_install(w, flags & O_CLOEXEC);
    if (wfd < 0)
    {
        sys_close(rfd);
        return wfd;
    }

    int fds[2] = { (int)rfd, (int)wfd };
    user_access_begin();
    memcpy((void *)user_fds, fds, sizeof(fds)); // user_fds may be misaligned
    user_access_end();
    return 0;
}

static int64_t sys_dup(int64_t fd)
{
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    file_ref(f);
    return fd_install(f, false);
}

static int64_t sys_dup2(int64_t old, int64_t new, uint64_t flags)
{
    AUTO_FILE struct file *f = fd_get(old);
    if (f == NULL || new < 0 || new >= (int64_t)thread_current_process()->nofile[0])
        return -EBADF;
    if (flags & ~(uint64_t)O_CLOEXEC)
        return -EINVAL;
    if (old == new)
        return new;

    file_ref(f);
    fd_set(new, f, flags & O_CLOEXEC);
    return new;
}


static int64_t sys_setgroups(uint64_t n, uint64_t user_list)
{
    uint32_t groups[SYS_NGROUPS];
    if (n > SYS_NGROUPS)
        return -EINVAL;
    if (n > 0 && copy_from_user(groups, user_list, n * sizeof(uint32_t)) < 0)
        return -EFAULT;
    return process_setgroups(n, groups);
}

static int64_t sys_getgroups(uint64_t n, uint64_t user_list)
{
    const struct cred *c = current_cred();
    if (n == 0)
        return c->ngroups;
    if (n < c->ngroups)
        return -EINVAL;
    uint32_t groups[SYS_NGROUPS];
    memcpy(groups, c->groups, c->ngroups * sizeof(uint32_t));
    return copy_to_user(user_list, groups, c->ngroups * sizeof(uint32_t)) < 0 ? -EFAULT : (int64_t)c->ngroups;
}
static int64_t sys_shmctl(int64_t id, int64_t cmd, uint64_t user_ds)
{
    struct sys_shmid_ds ds = { 0 };
    if (cmd == IPC_SET && copy_from_user(&ds, user_ds, sizeof(ds)) < 0)
        return -EFAULT;
    int64_t err = sysvshm_ctl(id, cmd, &ds);
    if (err == 0 && cmd == IPC_STAT && copy_to_user(user_ds, &ds, sizeof(ds)) < 0)
        return -EFAULT;
    return err;
}

// fcntl's record locks: arg is a struct sys_flock *
static int64_t record_lock(struct file *f, uint64_t cmd, uint64_t arg)
{
    struct sys_flock fl;
    if (copy_from_user(&fl, arg, sizeof(fl)) < 0)
        return -EFAULT;
    if (f->vnode == NULL || f->vnode->type == VFS_DIR)
        return -EBADF; // Linux locks pipes too; nothing here needs that
    if (fl.type != F_RDLCK && fl.type != F_WRLCK && fl.type != F_UNLCK)
        return -EINVAL;
    int acc = f->flags & O_ACCMODE;
    if (cmd != F_GETLK && ((fl.type == F_RDLCK && acc == O_WRONLY) || (fl.type == F_WRLCK && acc == O_RDONLY)))
        return -EBADF;
    int64_t base = fl.whence == SEEK_SET ? 0 : fl.whence == SEEK_CUR ? (int64_t)f->offset
                 : fl.whence == SEEK_END ? (int64_t)f->vnode->size : -1;
    if (base < 0)
        return -EINVAL;
    int64_t start = base + fl.start, len = fl.len;
    if (len < 0)
    {
        start += len;
        len = -len;
    }
    if (start < 0)
        return -EINVAL;
    uint64_t s = (uint64_t)start, e = len == 0 ? UINT64_MAX : s + (uint64_t)len;
    int64_t pid = thread_current_process()->pid;
    if (cmd != F_GETLK)
        return rlock_set(f->vnode->dev, f->vnode->ino, pid, fl.type, s, e, cmd == F_SETLKW);
    int type = fl.type;
    int64_t owner = 0;
    rlock_get(f->vnode->dev, f->vnode->ino, pid, &type, &s, &e, &owner);
    fl.type = (int16_t)type;
    if (type != F_UNLCK)
    {
        fl.whence = SEEK_SET;
        fl.start = (int64_t)s;
        fl.len = e == UINT64_MAX ? 0 : (int64_t)(e - s);
        fl.pid = (int32_t)owner;
    }
    return copy_to_user(arg, &fl, sizeof(fl));
}

static int64_t sys_flock(int64_t fd, uint64_t op)
{
    AUTO_FILE struct file *f = fd_get(fd);
    return f == NULL ? -EBADF : flock_file(f, op);
}

static int64_t sys_fcntl(int64_t fd, uint64_t cmd, uint64_t arg)
{
    struct process *p = thread_current_process();
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;

    switch (cmd)
    {
        case F_DUPFD:
        case F_DUPFD_CLOEXEC:
            if (arg >= p->nofile[0])
                return -EINVAL;
            file_ref(f);
            return fd_install_from(f, cmd == F_DUPFD_CLOEXEC, (int64_t)arg);
        case F_GETFD:
            return CLOEXEC_GET(p, fd) ? FD_CLOEXEC : 0;
        case F_SETFD:
            CLOEXEC_SET(p, fd, arg & FD_CLOEXEC);
            return 0;
        case F_GETFL:
            return f->flags;
        case F_SETFL:
            // every file that can block honours O_NONBLOCK (pipes, ttys, ptys, sockets, eventfd, /dev/dsp); disk files never block
            mutex_lock(&f->lock);
            f->flags = (f->flags & ~(uint32_t)(O_APPEND | O_NONBLOCK)) | (arg & (O_APPEND | O_NONBLOCK));
            mutex_unlock(&f->lock);
            return 0;
        case F_GETLK:
        case F_SETLK:
        case F_SETLKW:
            return record_lock(f, cmd, arg);
        default:
            return -EINVAL;
    }
}

static void fill_stat(struct sys_stat *st, uint32_t type, const struct vnode *v)
{
    *st = (struct sys_stat){ .type = type, .size = v->size, .mode = v->mode, .uid = v->uid, .gid = v->gid,
                             .dev = v->dev, .ino = v->ino, .nlink = v->nlink,
                             .atime = v->atime, .mtime = v->mtime, .ctime = v->ctime };
}

int64_t stat_fd(int64_t fd, struct sys_stat *st)
{
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;

    // pipes, sockets and the console have no vnode: they are the caller's, rw-------
    if (f->vnode != NULL)
        fill_stat(st, f->type, f->vnode);
    else
    {
        const struct cred *c = current_cred();
        *st = (struct sys_stat){ .type = f->type, .mode = 0600, .uid = c->euid, .gid = c->egid, .nlink = 1,
                                .ino = (uint64_t)f }; // unique while it is open
        if (f->type == SYS_STAT_SHM)
        {
            uint64_t npages;
            shm_pages(f, &npages);
            st->size = npages * PAGE_SIZE;
        }
    }
    return 0;
}

static int64_t sys_fstat(int64_t fd, uint64_t out)
{
    struct sys_stat st;
    int64_t err = stat_fd(fd, &st);
    return err < 0 ? err : copy_to_user(out, &st, sizeof(st));
}

// stat and (follow false) lstat
int64_t stat_path(uint64_t user_path, bool follow, struct sys_stat *st)
{
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    if (err < 0)
        return err;

    struct vnode *v = follow ? vfs_lookup(path) : vfs_lookup_link(path);
    if (v == NULL)
        return -ENOENT;
    fill_stat(st, v->type == VFS_DIR ? SYS_STAT_DIR : v->type == VFS_DEV ? devfs_stat_type(v)
                 : v->type == VFS_LINK ? SYS_STAT_LINK : v->type == VFS_SOCK ? SYS_STAT_SOCKET : SYS_STAT_FILE, v);
    vfs_put(v);
    return 0;
}

static int64_t sys_stat(uint64_t user_path, uint64_t out, bool follow)
{
    struct sys_stat st;
    int64_t err = stat_path(user_path, follow, &st);
    return err < 0 ? err : copy_to_user(out, &st, sizeof(st));
}

static int64_t sys_access(uint64_t user_path, uint64_t mode)
{
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    if (err < 0)
        return err;
    if (mode & ~(uint64_t)(VFS_R | VFS_W | VFS_X))
        return -EINVAL;

    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;
    const struct cred *c = current_cred();
    err = vfs_permitted_as(v, mode, c->ruid, c->rgid) ? 0 : -EACCES;
    vfs_put(v);
    return err;
}

static int64_t sys_chdir(uint64_t user_path)
{
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    if (err < 0)
        return err;

    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;
    err = v->type != VFS_DIR ? -ENOTDIR : !vfs_permitted(v, VFS_X) ? -EACCES : 0;
    vfs_put(v);
    if (err == 0)
        process_set_dirs(NULL, inside_root(path));
    return err;
}

int64_t sys_chroot(uint64_t user_path)
{
    char path[PATH_MAX], cwd[PATH_MAX];
    if (current_cred()->euid != 0)
        return -EPERM;
    int64_t err = copy_path_from_user(path, user_path);
    if (err < 0)
        return err;
    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;
    err = v->type != VFS_DIR ? -ENOTDIR : 0;
    vfs_put(v);
    if (err < 0)
        return err;
    if (strcmp(path, "/") == 0)
        path[0] = '\0';
    // a working directory outside the new root would lead out of it (it does on Linux): the root takes its place
    const struct process *p = thread_current_process();
    size_t n = strlen(path);
    ksnprintf(cwd, sizeof(cwd), "%s%s", p->root, p->cwd);
    bool in = strncmp(cwd, path, n) == 0 && cwd[n] == '/';
    process_set_dirs(path, in ? cwd + n : "/");
    return 0;
}

static int64_t sys_getcwd(uint64_t buf, uint64_t size)
{
    const char *cwd = thread_current_process()->cwd;
    size_t len = strlen(cwd) + 1;
    if (size < len)
        return -ERANGE;
    int64_t err = copy_to_user(buf, cwd, len);
    return err < 0 ? err : (int64_t)len;
}

static int64_t sys_getrandom(uint64_t buf, uint64_t len)
{
    uint64_t chunk[32];
    for (uint64_t done = 0; done < len; done += sizeof(chunk))
    {
        for (int i = 0; i < 32; i++)
            chunk[i] = random_u64();
        int64_t err = copy_to_user(buf + done, chunk, len - done < sizeof(chunk) ? len - done : sizeof(chunk));
        if (err < 0)
            return err;
    }
    return (int64_t)len;
}

static int64_t sys_shm(uint64_t size)
{
    int64_t err;
    struct file *f = shm_create(size, &err);
    return f != NULL ? fd_install(f, false) : err;
}

static int64_t sys_rename(uint64_t user_old, uint64_t user_new)
{
    char old_path[PATH_MAX], new_path[PATH_MAX];
    int64_t err = copy_path_from_user(old_path, user_old);
    if (err == 0)
        err = copy_path_from_user(new_path, user_new);
    return err < 0 ? err : vfs_rename(old_path, new_path);
}

static int64_t sys_link(uint64_t user_old, uint64_t user_new)
{
    char old_path[PATH_MAX], new_path[PATH_MAX];
    int64_t err = copy_path_from_user(old_path, user_old);
    if (err == 0)
        err = copy_path_from_user(new_path, user_new);
    return err < 0 ? err : vfs_link(old_path, new_path);
}

static int64_t sys_symlink(uint64_t user_target, uint64_t user_path)
{
    char target[PATH_MAX], path[PATH_MAX];
    int64_t err = copy_string_from_user(target, user_target, sizeof(target)); // as given: relative stays relative
    if (err == -E2BIG)
        err = -ENAMETOOLONG;
    if (err == 0)
        err = copy_path_from_user(path, user_path);
    return err < 0 ? err : vfs_symlink(target, path);
}

static int64_t sys_readlink(uint64_t user_path, uint64_t buf, uint64_t size)
{
    char path[PATH_MAX], target[PATH_MAX];
    int64_t n = copy_path_from_user(path, user_path);
    if (n == 0)
        n = vfs_readlink(path, target, size < sizeof(target) ? size : sizeof(target));
    if (n > 0 && copy_to_user(buf, target, (size_t)n) < 0)
        return -EFAULT;
    return n;
}

static int64_t sys_mkdir(uint64_t user_path, uint64_t mode)
{
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    return err < 0 ? err : vfs_create(path, VFS_DIR, mode & 07777 & ~thread_current_process()->umask, NULL);
}

static int64_t sys_chmod(uint64_t user_path, uint64_t mode)
{
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    return err < 0 ? err : vfs_chmod(path, mode & 07777);
}

static int64_t sys_chown(uint64_t user_path, uint64_t uid, uint64_t gid)
{
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    return err < 0 ? err : vfs_chown(path, (uint32_t)uid, (uint32_t)gid);
}

static int64_t sys_utimens(uint64_t user_path, uint64_t atime, uint64_t mtime)
{
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    return err < 0 ? err : vfs_utimens(path, (int64_t)atime, (int64_t)mtime);
}

static int64_t sys_inotify_add(int64_t fd, uint64_t user_path, uint64_t mask)
{
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    if (err < 0)
        return err;
    AUTO_FILE struct file *f = fd_get(fd);
    return f == NULL ? -EBADF : inotify_add(f, path, (uint32_t)mask);
}

static int64_t sys_inotify_rm(int64_t fd, int64_t wd)
{
    AUTO_FILE struct file *f = fd_get(fd);
    return f == NULL ? -EBADF : inotify_rm(f, (int)wd);
}

static int64_t sys_pivot_root(uint64_t user_path, uint64_t flags)
{
    struct process *p = thread_current_process();
    char path[PATH_MAX];
    int64_t err = copy_path_from_user(path, user_path);
    if (err < 0)
        return err;
    if (!p->own_root || (flags & ~(uint64_t)SYS_ROOT_RDONLY))
        return -EINVAL;
    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;
    err = v->type != VFS_DIR ? -ENOTDIR : !vfs_permitted(v, VFS_X) ? -EACCES : 0;
    vfs_put(v);
    if (err < 0)
        return err;
    process_set_dirs(strcmp(path, "/") == 0 ? "" : path, "/");
    if (flags & SYS_ROOT_RDONLY)
        p->root_rdonly = true;
    return 0;
}

#define LAYERS_MAX 16384 // an overlay's paths

static int64_t sys_mount(uint64_t user_source, uint64_t user_path, bool mount)
{
    char source[PATH_MAX], path[PATH_MAX], plain[64];
    if (thread_current_process()->own_root || (mount && current_cred()->euid != 0)) // M38b: a sandbox has the mounts it was given
        return -EPERM;
    int64_t err = copy_path_from_user(path, user_path);
    if (err == 0 && current_cred()->euid != 0 && !vfs_mount_mine(path))
        return -EPERM;
    if (err == 0 && mount)
        err = copy_path_from_user(source, user_source);
    if (err < 0 || !mount)
        return err < 0 ? err : vfs_umount(path);
    ksnprintf(plain, sizeof(plain), "%s", source);
    return vfs_mount_dev(plain, path);
}

static int64_t sys_fuse_mount(int64_t fd, uint64_t user_path, uint64_t user_type, uint64_t flags)
{
    char path[PATH_MAX], type[32];
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    int64_t err = copy_path_from_user(path, user_path);
    if (err == 0)
        err = copy_string_from_user(type, user_type, sizeof(type));
    if (err < 0)
        return err;
    if (thread_current_process()->own_root)
        return -EPERM;
    if (strncmp(type, "fuse", 4) != 0 || (type[4] != '.' && type[4] != '\0') || flags > UINT32_MAX)
        return -EINVAL;
    for (const char *p = type; *p != '\0'; p++) // it is a word in /proc/mounts
        if (*p <= ' ' || *p > '~')
            return -EINVAL;
    return fuse_mount(f, path, type, (uint32_t)flags);
}

static int64_t sys_bind_dir(uint64_t user_source, uint64_t user_path)
{
    char source[PATH_MAX], path[PATH_MAX];
    if (current_cred()->euid != 0 || thread_current_process()->own_root)
        return -EPERM;
    int64_t err = copy_path_from_user(source, user_source);
    if (err == 0)
        err = copy_path_from_user(path, user_path);
    return err < 0 ? err : vfs_bind(source, path);
}

static int64_t sys_overlay(uint64_t user_layers, uint64_t user_path, uint64_t flags)
{
    char path[PATH_MAX];
    if (current_cred()->euid != 0 || thread_current_process()->own_root)
        return -EPERM;
    if (flags & ~(uint64_t)SYS_OVERLAY_RDONLY)
        return -EINVAL;
    int64_t err = copy_path_from_user(path, user_path);
    if (err < 0)
        return err;
    char *layers = kmalloc(LAYERS_MAX);
    err = copy_string_from_user(layers, user_layers, LAYERS_MAX);
    if (err == 0)
        err = vfs_overlay(layers, path, flags & SYS_OVERLAY_RDONLY);
    kfree(layers);
    return err;
}

static int64_t sys_swap(uint64_t user_source)
{
    char path[PATH_MAX];
    if (current_cred()->euid != 0 || thread_current_process()->own_root)
        return -EPERM;
    char word[4];
    if (user_source != 0 && copy_string_from_user(word, user_source, sizeof(word)) == 0 && strcmp(word, "ram") == 0)
        return swap_on(word); // not a path
    int64_t err = user_source == 0 ? 0 : copy_path_from_user(path, user_source);
    return err < 0 ? err : user_source == 0 ? swap_off() : swap_on(path);
}

static int64_t sys_rlimit(uint64_t resource, uint64_t user_new, uint64_t user_old)
{
    uint64_t set[2], old[2];
    if (user_new != 0 && copy_from_user(set, user_new, sizeof(set)) < 0)
        return -EFAULT;
    int64_t err = resource > SYS_RLIMIT_AS ? -EINVAL : process_rlimit((int)resource, user_new ? set : NULL, old);
    return err < 0 ? err : user_old != 0 ? copy_to_user(user_old, old, sizeof(old)) : 0;
}

static int64_t sys_efivar(uint64_t op, uint64_t user)
{
    struct sys_efivar v;
    if (current_cred()->euid != 0 || thread_current_process()->own_root)
        return -EPERM;
    int64_t err = copy_from_user(&v, user, sizeof(v));
    if (err < 0)
        return err;
    if (v.size > 65536 || v.name[sizeof(v.name) - 1] != '\0')
        return -EINVAL;
    if (op == SYS_EFIVAR_NEXT)
    {
        err = efi_next_variable(v.name, sizeof(v.name), v.guid);
        return err == 0 ? copy_to_user(user, &v, sizeof(v)) : err;
    }
    void *data = kmalloc(v.size + 1);
    if (op == SYS_EFIVAR_GET)
    {
        err = efi_get_variable(v.name, v.guid, &v.attrs, data, v.size);
        if (err >= 0 && (copy_to_user(v.data, data, (uint64_t)err) < 0 || copy_to_user(user, &v, sizeof(v)) < 0))
            err = -EFAULT;
    }
    else if (op == SYS_EFIVAR_SET)
    {
        err = copy_from_user(data, v.data, v.size);
        if (err == 0)
            err = efi_set_variable(v.name, v.guid, v.attrs, data, v.size);
    }
    else
        err = -EINVAL;
    kfree(data);
    return err;
}

static int64_t sys_xattr(uint64_t user_path, int64_t fd, uint64_t user_name, uint64_t user_value, uint64_t size, uint64_t flags, bool set)
{
    char path[PATH_MAX], name[XATTR_NAME_MAX + 1];
    AUTO_FILE struct file *f = NULL;
    int64_t err = 0;
    if (user_path != 0)
        err = copy_path_from_user(path, user_path);
    else if ((f = fd_get(fd)) == NULL || f->vnode == NULL)
        err = -EBADF;
    if (err == 0 && (user_name != 0 || set))
        err = copy_string_from_user(name, user_name, sizeof(name));
    if (err < 0)
        return err == -E2BIG ? -ERANGE : err;
    bool remove = set && (flags & 0x200);
    if (size > XATTR_SIZE_MAX)
    {
        if (set)
            return -E2BIG;
        size = XATTR_SIZE_MAX;
    }
    char *value = kmalloc(size + 1); // never NULL, which means remove
    if (set && !remove)
        err = copy_from_user(value, user_value, size);
    struct vnode *v = err < 0 || f != NULL ? NULL : flags & 0x100 ? vfs_lookup_link(path) : vfs_lookup(path), *at = f != NULL ? f->vnode : v;
    if (err == 0 && at == NULL)
        err = -ENOENT;
    else if (err == 0 && set)
        err = vfs_setxattr(at, f == NULL ? path : f->path, name, remove ? NULL : value, size, flags & 3);
    else if (err == 0)
    {
        err = vfs_getxattr(at, user_name != 0 ? name : NULL, value, size);
        if (err > 0 && size != 0 && copy_to_user(user_value, value, (uint64_t)err) < 0)
            err = -EFAULT;
    }
    if (v != NULL)
        vfs_put(v);
    kfree(value);
    return err;
}

static int64_t sys_mlock(struct uspace *mem, uint64_t addr, uint64_t len, uint64_t how)
{
    uint64_t limit = current_cred()->euid == 0 ? UINT64_MAX : thread_current_process()->memlock[0];
    return how > 2 ? -EINVAL : how == 2 ? uspace_mlockall(mem, addr, limit) : uspace_mlock(mem, addr, len, how == 1, limit);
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
    int64_t err = copy_path_from_user(path, user_path);
    if (err == 0 && (flags & ~(uint64_t)AT_REMOVEDIR) != 0)
        err = -EINVAL;
    return err < 0 ? err : vfs_unlink(path, flags & AT_REMOVEDIR);
}

static int64_t sys_ftruncate(int64_t fd, int64_t size)
{
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (f->type != SYS_STAT_FILE || (f->flags & O_ACCMODE) == O_RDONLY || size < 0)
        return -EINVAL;
    return vfs_truncate(f->vnode, (uint64_t)size);
}

static int64_t sys_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int64_t fd, int64_t offset)
{
    struct uspace *mem = &thread_current_process()->mem;
    if ((flags & MAP_ANONYMOUS) && (flags & MAP_SHARED) && !(flags & MAP_PRIVATE))
    {
        // shared anonymous memory (M45b): the pages of a SYS_SHM object, which the mapping keeps
        // (and a fork shares) after the object itself is gone.
        // shortcut: allocated at once, up to SHM_MAX, and never PROT_NONE; demand-zero shared pages if a
        // program maps big regions it barely touches
        if (!(prot & PROT_READ))
            prot |= PROT_READ;
        int64_t err;
        struct file *shm = shm_create(len, &err);
        if (shm == NULL)
            return err == -EINVAL ? -ENOMEM : err;
        uint64_t npages;
        const uint64_t *pages = shm_pages(shm, &npages);
        int64_t r = uspace_mmap(mem, addr, len, prot, flags & ~(uint64_t)MAP_ANONYMOUS, NULL, 0, false, pages);
        file_unref(shm);
        return r;
    }
    if (flags & MAP_ANONYMOUS)
        return uspace_mmap(mem, addr, len, prot, flags, NULL, 0, false, NULL);

    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    uint64_t vcpu_pages;
    const uint64_t *vcpu = kvm_run_pages(f, &vcpu_pages); // a virtual cpu's (M52b)
    if (f->type == SYS_STAT_SHM || vcpu != NULL)
    {
        uint64_t npages;
        const uint64_t *pages = vcpu != NULL ? (npages = vcpu_pages, vcpu) : shm_pages(f, &npages);
        // PROT_NONE would need the pages mapped without PTE_USER: not worth it
        if (offset < 0 || offset % PAGE_SIZE != 0 || !(prot & PROT_READ) || len == 0
            || (uint64_t)offset / PAGE_SIZE > npages || len > (npages - offset / PAGE_SIZE) * PAGE_SIZE)
            return -EINVAL;
        return uspace_mmap(mem, addr, len, prot, flags, NULL, 0, false, pages + offset / PAGE_SIZE);
    }
    if (f->type != SYS_STAT_FILE || (f->flags & O_ACCMODE) == O_WRONLY)
        return f->type == SYS_STAT_FILE ? -EACCES : -ENODEV;
    if (offset < 0 || offset % PAGE_SIZE != 0)
        return -EINVAL;
    if (f->path != NULL)
        pcache_set_path(f->vnode, f->path);
    return uspace_mmap(mem, addr, len, prot, flags, f->vnode, (uint64_t)offset, (f->flags & O_ACCMODE) == O_RDWR, NULL);
}

static int64_t sys_seek(int64_t fd, int64_t offset, uint64_t whence)
{
    AUTO_FILE struct file *f = fd_get(fd);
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
    AUTO_FILE struct file *f = fd_get(fd);
    struct vfs_dirent d;

    if (f == NULL)
        return -EBADF;
    if (f->type != SYS_STAT_DIR)
        return -ENOTDIR;
    if (!user_writable(out, sizeof(struct sys_dirent)))
        return -EFAULT;

    mutex_lock(&f->lock);
    int got = vfs_readdir(f->vnode, f->offset, &d);
    if (got == 0)
        f->offset = d.next;
    mutex_unlock(&f->lock);
    if (got != 0)
        return got == -1 ? 0 : got; // no more entries

    struct sys_dirent u;
    memcpy(u.name, d.name, sizeof(u.name));
    u.type = d.type == VFS_DIR ? SYS_STAT_DIR : d.type == VFS_DEV ? SYS_STAT_CHR : d.type == VFS_DISK ? SYS_STAT_BLK : d.type == VFS_LINK ? SYS_STAT_LINK
           : d.type == VFS_SOCK ? SYS_STAT_SOCKET : SYS_STAT_FILE;
    user_access_begin();
    memcpy((void *)out, &u, sizeof(u)); // out may be misaligned
    user_access_end();
    return 1;
}

// ---- sockets ----

static struct file *socket_get(int64_t fd, int64_t *err)
{
    struct file *f = fd_get(fd); // the caller's reference: declare the result AUTO_FILE
    *err = f == NULL ? -EBADF : f->type != SYS_STAT_SOCKET ? -ENOTSOCK : 0;
    if (*err != 0 && f != NULL)
        file_unref(f);
    return *err == 0 ? f : NULL;
}

static int64_t copy_addr_from_user(union sys_sockaddr *addr, uint64_t user, uint64_t len)
{
    memset(addr, 0, sizeof(*addr));
    if (len < sizeof(addr->family) || copy_from_user(&addr->family, user, sizeof(addr->family)) < 0)
        return len < sizeof(addr->family) ? -EINVAL : -EFAULT;
    if (addr->family != SYS_AF_INET && addr->family != SYS_AF_INET6)
        return -EAFNOSUPPORT;
    uint32_t size = sys_sockaddr_size(addr);
    if (len < size)
        return -EINVAL;
    return copy_from_user(addr, user, size);
}

// checked before a call that would lose data if the address can't be written afterwards
static bool addr_writable(uint64_t user, uint64_t user_len)
{
    uint32_t len;
    return copy_from_user(&len, user_len, sizeof(len)) == 0 && (len == 0 || user_writable(user, len));
}

// as Linux: at most *user_len bytes of addr, then *user_len = its whole size
static int64_t copy_addr_to_user(uint64_t user, uint64_t user_len, const union sys_sockaddr *addr)
{
    uint32_t len;
    if (copy_from_user(&len, user_len, sizeof(len)) < 0)
        return -EFAULT;
    uint32_t size = sys_sockaddr_size(addr);
    if (len > 0 && copy_to_user(user, addr, len < size ? len : size) < 0)
        return -EFAULT;
    len = size;
    return copy_to_user(user_len, &len, sizeof(len));
}

// An AF_UNIX address from the user: its path made absolute and canonical
static int64_t copy_un_from_user(char path[PATH_MAX], uint64_t user, uint64_t len)
{
    struct sys_sockaddr_un a;
    if (len <= sizeof(a.family) || len > sizeof(a))
        return -EINVAL;
    memset(&a, 0, sizeof(a));
    if (copy_from_user(&a, user, len) < 0)
        return -EFAULT;
    if (a.family != SYS_AF_UNIX)
        return -EAFNOSUPPORT;
    char raw[sizeof(a.path) + 1];
    memcpy(raw, a.path, sizeof(a.path));
    raw[sizeof(a.path)] = '\0'; // a path may fill the whole array
    if (raw[0] == '\0')
        return -ENOENT; // shortcut: no abstract names (a leading NUL); a path in the VFS is needed
    int64_t err = vfs_abspath(thread_current_process()->cwd, raw, path);
    return err < 0 ? err : under_root(path);
}

// as copy_addr_to_user, for an AF_UNIX name ("" for an unnamed socket: just the family)
static int64_t copy_un_to_user(uint64_t user, uint64_t user_len, const char *path)
{
    struct sys_sockaddr_un a = { .family = SYS_AF_UNIX };
    size_t n = strlen(path);
    memcpy(a.path, path, n);
    uint32_t len, size = (uint32_t)(sizeof(a.family) + (n > 0 ? n + 1 : 0));
    if (copy_from_user(&len, user_len, sizeof(len)) < 0)
        return -EFAULT;
    if (len > 0 && copy_to_user(user, &a, len < size ? len : size) < 0)
        return -EFAULT;
    return copy_to_user(user_len, &size, sizeof(size));
}

static int64_t sys_socket(int64_t domain, int64_t type, int64_t protocol)
{
    if (domain != SYS_AF_UNIX && thread_current_process()->no_net)
        return -EACCES; // M38b: a network namespace with no interfaces
    int64_t err;
    struct file *f = domain == SYS_AF_UNIX ? unix_open(type, &err) : socket_open(domain, type, protocol, &err);
    return f != NULL ? fd_install(f, type & SYS_SOCK_CLOEXEC) : err;
}

static int64_t sys_socketpair(int64_t domain, int64_t type, int64_t protocol, uint64_t user_fds)
{
    (void)protocol;
    if (domain != SYS_AF_UNIX)
        return -EOPNOTSUPP;
    if (!user_writable(user_fds, 2 * sizeof(int32_t)))
        return -EFAULT;
    struct file *f[2];
    int64_t err = unix_socketpair(type, f);
    if (err < 0)
        return err;
    int32_t fds[2] = { -1, -1 };
    fds[0] = (int32_t)fd_install(f[0], type & SYS_SOCK_CLOEXEC);
    if (fds[0] < 0)
    {
        file_unref(f[1]);
        return fds[0];
    }
    fds[1] = (int32_t)fd_install(f[1], type & SYS_SOCK_CLOEXEC);
    if (fds[1] < 0)
    {
        sys_close(fds[0]);
        return fds[1];
    }
    return copy_to_user(user_fds, fds, sizeof(fds));
}

static int64_t sys_connect_bind(int64_t fd, uint64_t user_addr, uint64_t len, bool bind)
{
    union sys_sockaddr addr;
    int64_t err;
    AUTO_FILE struct file *f = socket_get(fd, &err);
    if (f != NULL && unix_is(f))
    {
        char path[PATH_MAX];
        if ((err = copy_un_from_user(path, user_addr, len)) < 0)
            return err;
        return bind ? unix_bind(f, path) : unix_connect(f, path);
    }
    if (f != NULL)
        err = copy_addr_from_user(&addr, user_addr, len);
    if (err < 0)
        return err;
    return bind ? socket_bind(f, &addr) : socket_connect(f, &addr);
}

static int64_t sys_listen(int64_t fd, int64_t backlog)
{
    int64_t err;
    AUTO_FILE struct file *f = socket_get(fd, &err);
    return f == NULL ? err : unix_is(f) ? unix_listen(f, backlog) : socket_listen(f, backlog);
}

static int64_t sys_accept(int64_t fd, uint64_t user_addr, uint64_t user_len, uint64_t flags)
{
    if (flags & ~(uint64_t)(SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC))
        return -EINVAL;
    int64_t err;
    AUTO_FILE struct file *f = socket_get(fd, &err);
    if (f == NULL)
        return err;
    if (user_addr != 0 && !addr_writable(user_addr, user_len))
        return -EFAULT;

    union sys_sockaddr peer;
    bool local = unix_is(f);
    struct file *conn = local ? unix_accept(f, f->flags & SYS_SOCK_NONBLOCK, &err) : socket_accept(f, &peer, &err);
    if (conn == NULL)
        return err;
    // the client is unnamed: AF_UNIX connections come from sockets that didn't bind
    if (user_addr != 0 && (err = local ? copy_un_to_user(user_addr, user_len, "")
                                       : copy_addr_to_user(user_addr, user_len, &peer)) < 0)
    {
        file_unref(conn);
        return err;
    }
    conn->flags |= flags & SYS_SOCK_NONBLOCK;
    return fd_install(conn, flags & SYS_SOCK_CLOEXEC);
}

static int64_t sys_epoll_create(uint64_t flags)
{
    if (flags & ~(uint64_t)SYS_SOCK_CLOEXEC)
        return -EINVAL;
    return fd_install(epoll_new(), flags & SYS_SOCK_CLOEXEC);
}

static int64_t sys_epoll_ctl(int64_t epfd, int64_t op, int64_t fd, uint64_t user_event)
{
    AUTO_FILE struct file *ep = fd_get(epfd);
    AUTO_FILE struct file *target = fd_get(fd);
    if (ep == NULL || target == NULL)
        return -EBADF;
    struct sys_epoll_event ev = { 0 };
    if (op != SYS_EPOLL_DEL)
    {
        int64_t err = copy_from_user(&ev, user_event, sizeof(ev));
        if (err < 0)
            return err;
    }
    if (op != SYS_EPOLL_ADD && op != SYS_EPOLL_DEL && op != SYS_EPOLL_MOD)
        return -EINVAL;
    return epoll_control(ep, (int)op, (int)fd, target, ev.events, ev.data);
}

static int64_t sys_epoll_wait(int64_t epfd, uint64_t user_out, uint64_t max, int64_t timeout_ms)
{
    AUTO_FILE struct file *ep = fd_get(epfd);
    if (ep == NULL)
        return -EBADF;
    if (max == 0 || max > 1024)
        return -EINVAL;
    if (!user_writable(user_out, max * sizeof(struct sys_epoll_event)))
        return -EFAULT;
    struct sys_epoll_event *out = kmalloc(max * sizeof(*out));
    int64_t n = epoll_poll(ep, out, (uint32_t)max, timeout_ms);
    if (n > 0 && copy_to_user(user_out, out, (size_t)n * sizeof(*out)) < 0)
        n = -EFAULT;
    kfree(out);
    return n;
}

static int64_t sys_eventfd(uint64_t initial, uint64_t flags)
{
    if (flags & ~(uint64_t)(SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC))
        return -EINVAL;
    return fd_install(eventfd_new(initial, flags & SYS_SOCK_NONBLOCK), flags & SYS_SOCK_CLOEXEC);
}

#define SO_PASSCRED 16 // AF_UNIX: each message comes with who sent it (SCM_CREDENTIALS)

// setsockopt(fd, level, name, value, len) and getsockopt(..., int *len)
static int64_t sys_sockopt(int64_t fd, bool set, int64_t level, int64_t name, uint64_t user_val, uint64_t arg)
{
    int64_t err;
    AUTO_FILE struct file *f = socket_get(fd, &err);
    if (f == NULL)
        return err;
    if (unix_is(f) && set)
    {
        int32_t on = 0;
        if (level == SYS_SOL_SOCKET && name == SO_PASSCRED && (arg < sizeof(on) || copy_from_user(&on, user_val, sizeof(on)) < 0))
            return arg < sizeof(on) ? -EINVAL : -EFAULT;
        if (level == SYS_SOL_SOCKET && name == SO_PASSCRED)
            unix_passcred(f, on != 0);
        return 0; // shortcut: AF_UNIX sockets take and ignore the other options
    }
    uint8_t val[16] = { 0 };
    uint32_t len;
    if (set)
    {
        len = (uint32_t)arg;
        if (len > sizeof(val) || (err = copy_from_user(val, user_val, len)) < 0)
            return len > sizeof(val) ? -EINVAL : err;
        return socket_option(f, true, (int)level, (int)name, val, &len);
    }
    // SO_PEERSEC, SO_PEERGROUPS, SO_PEERPIDFD: 0 would be an answer (dbus-daemon closes the pidfd it gets, so another client's fd 0)
    if (level == SYS_SOL_SOCKET && (name == 31 || name == 59 || name == 77))
        return -ENOPROTOOPT;
    int32_t user_len;
    if ((err = copy_from_user(&user_len, arg, sizeof(user_len))) < 0)
        return err;
    len = user_len < 0 ? 0 : (uint32_t)user_len > sizeof(val) ? sizeof(val) : (uint32_t)user_len;
    if (unix_is(f))
    {
        struct unix_cred peer = unix_peer(f);
        int32_t type = level == SYS_SOL_SOCKET && name == SO_PASSCRED ? unix_passcred(f, -1) : unix_type(f);
        peer.pid = (int32_t)process_number(peer.pid);
        bool cred = level == SYS_SOL_SOCKET && name == 17; // SO_PEERCRED; the others are 0 (SO_ERROR), but for SO_TYPE and SO_PASSCRED
        memcpy(val, cred ? (void *)&peer : (void *)&type, cred ? sizeof(peer) : level == SYS_SOL_SOCKET && (name == 3 || name == SO_PASSCRED) ? sizeof(type) : 0);
        uint32_t size = cred ? sizeof(peer) : sizeof(type);
        len = len < size ? len : size;
    }
    else if ((err = socket_option(f, false, (int)level, (int)name, val, &len)) < 0)
        return err;
    int32_t out_len = (int32_t)len;
    if ((err = copy_to_user(user_val, val, len)) < 0 || (err = copy_to_user(arg, &out_len, sizeof(out_len))) < 0)
        return err;
    return 0;
}

static int64_t sys_sendto(int64_t fd, uint64_t buf, uint64_t len, uint64_t flags, uint64_t user_addr, uint64_t addr_len)
{
    union sys_sockaddr addr;
    int64_t err;
    AUTO_FILE struct file *f = socket_get(fd, &err);
    if (f == NULL)
        return err;
    if (!user_readable(buf, len))
        return -EFAULT;
    if (unix_is(f)) // a stream ignores an address; a datagram socket sends to it
    {
        char path[PATH_MAX];
        if (user_addr != 0 && (err = copy_un_from_user(path, user_addr, addr_len)) < 0)
            return err;
        user_access_begin();
        int64_t n = unix_send(f, user_addr != 0 ? path : NULL, (const void *)buf, len, NULL, 0, flags & (SYS_MSG_DONTWAIT | SYS_MSG_NOSIGNAL));
        user_access_end();
        return n;
    }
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
    AUTO_FILE struct file *f = socket_get(fd, &err);
    if (f == NULL)
        return err;
    if (!user_writable(buf, len) || (user_addr != 0 && !addr_writable(user_addr, user_len)))
        return -EFAULT;
    if (unix_is(f))
    {
        uint32_t nfiles = 0;
        int32_t mf;
        user_access_begin();
        int64_t n = unix_recv(f, (void *)buf, len, NULL, &nfiles, &mf, flags & (SYS_MSG_DONTWAIT | SYS_MSG_PEEK), NULL);
        user_access_end();
        if (n >= 0 && user_addr != 0 && (err = copy_un_to_user(user_addr, user_len, "")) < 0)
            return err;
        return n;
    }

    union sys_sockaddr from;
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
    AUTO_FILE struct file *f = socket_get(fd, &err);
    return f == NULL ? err : unix_is(f) ? unix_shutdown(f, how) : socket_shutdown(f, how);
}

static int64_t sys_sockname(int64_t fd, uint64_t user_addr, uint64_t user_len, bool peer)
{
    union sys_sockaddr addr;
    int64_t err;
    AUTO_FILE struct file *f = socket_get(fd, &err);
    if (f != NULL && unix_is(f))
    {
        char path[UNIX_PATH_MAX];
        err = unix_name(f, peer, path);
        return err < 0 ? err : copy_un_to_user(user_addr, user_len, path);
    }
    if (f != NULL)
        err = socket_name(f, peer, &addr);
    return err < 0 ? err : copy_addr_to_user(user_addr, user_len, &addr);
}

#define MSG_IOV_MAX 64 // shortcut: sendmsg and recvmsg take at most 64 iovecs (Linux: 1024)

static int64_t copy_msg_from_user(struct sys_msghdr *m, struct sys_iovec iov[MSG_IOV_MAX], uint64_t user)
{
    if (copy_from_user(m, user, sizeof(*m)) < 0)
        return -EFAULT;
    if (m->iovlen > MSG_IOV_MAX)
        return -EMSGSIZE;
    if (m->iovlen > 0 && copy_from_user(iov, m->iov, m->iovlen * sizeof(iov[0])) < 0)
        return -EFAULT;
    return 0;
}

// sendmsg: the iovecs in turn; on AF_UNIX the files of SYS_SCM_RIGHTS records go with the first byte
static int64_t sys_sendmsg(int64_t fd, uint64_t user_msg, uint64_t flags)
{
    struct sys_msghdr m;
    struct sys_iovec iov[MSG_IOV_MAX];
    int64_t err;
    AUTO_FILE struct file *f = socket_get(fd, &err);
    if (f == NULL)
        return err;
    if ((err = copy_msg_from_user(&m, iov, user_msg)) < 0)
        return err;
    for (uint32_t i = 0; i < m.iovlen; i++)
        if (!user_readable(iov[i].base, iov[i].len))
            return -EFAULT;

    union sys_sockaddr addr;
    bool local = unix_is(f);
    if (!local && m.name != 0 && (err = copy_addr_from_user(&addr, m.name, m.namelen)) < 0)
        return err;

    struct file *files[UNIX_RIGHTS_MAX];
    uint32_t nfiles = 0;
    if (local && m.control != 0)
    {
        // the records, each a header and its fds, 8-byte aligned
        uint64_t off = 0;
        while (err == 0 && off + sizeof(struct sys_cmsghdr) <= m.controllen)
        {
            struct sys_cmsghdr h;
            if (copy_from_user(&h, m.control + off, sizeof(h)) < 0)
                err = -EFAULT;
            else if (h.len < sizeof(h) || h.len > m.controllen - off)
                err = -EINVAL;
            else if (h.level == SYS_SOL_SOCKET && h.type == SYS_SCM_RIGHTS)
            {
                uint64_t n = (h.len - sizeof(h)) / sizeof(int32_t);
                for (uint64_t i = 0; err == 0 && i < n; i++)
                {
                    int32_t sent_fd;
                    struct file *sf;
                    if (copy_from_user(&sent_fd, m.control + off + sizeof(h) + i * sizeof(int32_t), sizeof(sent_fd)) < 0)
                        err = -EFAULT;
                    else if (nfiles == UNIX_RIGHTS_MAX)
                        err = -EINVAL; // shortcut: 16 files a message (Linux: 253)
                    else if ((sf = fd_get(sent_fd)) == NULL)
                        err = -EBADF;
                    // an epoll keeps what it watches open: that could be the socket it travels through. For AF_UNIX
                    // sockets see rights_queue in unix.c
                    else if (sf->type == SYS_STAT_EPOLL)
                    {
                        file_unref(sf);
                        err = -EINVAL;
                    }
                    else
                        files[nfiles++] = sf; // fd_get's reference goes with it
                }
            }
            off += (h.len + 7) & ~7ULL;
        }
        if (err < 0)
        {
            for (uint32_t i = 0; i < nfiles; i++)
                file_unref(files[i]);
            return err;
        }
    }

    char path[PATH_MAX];
    if (local && m.name != 0 && (err = copy_un_from_user(path, m.name, m.namelen)) < 0)
    {
        for (uint32_t i = 0; i < nfiles; i++)
            file_unref(files[i]);
        return err;
    }
    const char *to = local && m.name != 0 ? path : NULL;
    if (local ? unix_type(f) != SYS_SOCK_STREAM : m.iovlen > 1 && !socket_is_stream(f)) // a datagram: every iovec in one message
    {
        uint64_t total = 0;
        for (uint32_t i = 0; i < m.iovlen; i++)
            total += iov[i].len;
        if (total > 65536)
        {
            for (uint32_t i = 0; i < nfiles; i++)
                file_unref(files[i]);
            return -EMSGSIZE;
        }
        char *msg = kmalloc(total > 0 ? total : 1);
        uint64_t at = 0;
        for (uint32_t i = 0; i < m.iovlen && err == 0; at += iov[i].len, i++)
            err = copy_from_user(msg + at, iov[i].base, iov[i].len);
        int64_t n = err < 0 ? err
                  : local ? unix_send(f, to, msg, total, files, nfiles, flags & (SYS_MSG_DONTWAIT | SYS_MSG_NOSIGNAL))
                          : socket_sendto(f, msg, total, flags, m.name != 0 ? &addr : NULL);
        if (err < 0)
            for (uint32_t i = 0; i < nfiles; i++)
                file_unref(files[i]);
        kfree(msg);
        return n;
    }

    int64_t total = 0;
    for (uint32_t i = 0; i < m.iovlen; i++)
    {
        if (iov[i].len == 0)
            continue;
        user_access_begin();
        int64_t n = local ? unix_send(f, to, (const void *)iov[i].base, iov[i].len, files, nfiles, flags & (SYS_MSG_DONTWAIT | SYS_MSG_NOSIGNAL))
                          : socket_sendto(f, (const void *)iov[i].base, iov[i].len, flags, m.name != 0 ? &addr : NULL);
        user_access_end();
        nfiles = 0; // the files went with the first send, or back if it failed
        if (n < 0)
            return total > 0 ? total : n;
        total += n;
        if ((uint64_t)n < iov[i].len)
            break;
    }
    for (uint32_t i = 0; i < nfiles; i++) // nothing to send them with
        file_unref(files[i]);
    return total;
}

// recvmsg: into the first non-empty iovec only (a stream read may always come up short); on
// AF_UNIX, the files that came with the bytes become fds in one SYS_SCM_RIGHTS record, after the sender's SCM_CREDENTIALS
static void free_bounce(char **p)
{
    kfree(*p);
}

static int64_t sys_recvmsg(int64_t fd, uint64_t user_msg, uint64_t flags)
{
    struct sys_msghdr m;
    struct sys_iovec iov[MSG_IOV_MAX];
    int64_t err;
    AUTO_FILE struct file *f = socket_get(fd, &err);
    if (f == NULL)
        return err;
    if ((err = copy_msg_from_user(&m, iov, user_msg)) < 0)
        return err;
    // more than one buffer: through one of ours, or the rest of a datagram would be lost
    uint64_t buf = m.iovlen > 0 ? iov[0].base : 0, len = 0;
    for (uint32_t i = 0; i < m.iovlen; i++)
    {
        if (!user_writable(iov[i].base, iov[i].len))
            return -EFAULT;
        len = iov[i].len < 65536 - len || m.iovlen == 1 ? len + iov[i].len : 65536;
    }
    if (m.control != 0 && !user_writable(m.control, m.controllen))
        return -EFAULT;
    __attribute__((cleanup(free_bounce))) char *bounce = m.iovlen > 1 && len > 0 ? kmalloc(len) : NULL;
    if (bounce != NULL)
        buf = (uint64_t)bounce;

    int64_t n;
    m.flags = 0;
    if (unix_is(f))
    {
        struct file *files[UNIX_RIGHTS_MAX];
        // who sent it, if asked for, goes first, then the files
        struct { struct sys_cmsghdr h; struct unix_cred who; uint32_t pad; } from = { .h = { .len = sizeof(from.h) + sizeof(from.who), .level = SYS_SOL_SOCKET, .type = 2 } };
        bool wanted = unix_passcred(f, -1), named = wanted && m.control != 0 && m.controllen >= from.h.len;
        uint64_t control = m.control + (named ? sizeof(from) : 0), space = m.control == 0 ? 0 : !named ? m.controllen : m.controllen > sizeof(from) ? m.controllen - sizeof(from) : 0;
        uint64_t room = space > sizeof(struct sys_cmsghdr) ? (space - sizeof(struct sys_cmsghdr)) / sizeof(int32_t) : 0;
        uint32_t nfiles = room < UNIX_RIGHTS_MAX ? (uint32_t)room : UNIX_RIGHTS_MAX;
        int32_t mf;
        user_access_begin();
        n = unix_recv(f, (void *)buf, len, files, &nfiles, &mf, flags & (SYS_MSG_DONTWAIT | SYS_MSG_PEEK), &from.who);
        user_access_end();
        if (n < 0)
            return n;
        int32_t fds[UNIX_RIGHTS_MAX];
        uint32_t got = 0;
        for (uint32_t k = 0; k < nfiles; k++)
        {
            int64_t nfd = fd_install(files[k], flags & SYS_MSG_CMSG_CLOEXEC); // takes the reference, even on failure
            if (nfd < 0)
                mf |= SYS_MSG_CTRUNC;
            else
                fds[got++] = (int32_t)nfd;
        }
        m.flags = mf | (wanted && !named && m.control != 0 ? SYS_MSG_CTRUNC : 0);
        m.controllen = 0;
        if (named)
        {
            from.who.pid = (int32_t)process_number(from.who.pid);
            copy_to_user(m.control, &from, from.h.len);
            m.controllen = space > 0 ? sizeof(from) : from.h.len;
        }
        if (got > 0)
        {
            struct sys_cmsghdr h = { .len = sizeof(h) + got * sizeof(int32_t), .level = SYS_SOL_SOCKET,
                                     .type = SYS_SCM_RIGHTS };
            copy_to_user(control, &h, sizeof(h));
            copy_to_user(control + sizeof(h), fds, got * sizeof(int32_t));
            m.controllen += (h.len + 7) & ~7ULL;
        }
        m.namelen = 0; // the peer is unnamed (see sys_accept)
    }
    else
    {
        union sys_sockaddr from;
        user_access_begin();
        n = socket_recvfrom(f, (void *)buf, len, flags, m.name != 0 ? &from : NULL);
        user_access_end();
        if (n < 0)
            return n;
        if (m.name != 0)
        {
            uint32_t size = sys_sockaddr_size(&from);
            uint32_t k = m.namelen < size ? m.namelen : size;
            if (copy_to_user(m.name, &from, k) < 0)
                return -EFAULT;
            m.namelen = size;
        }
        m.controllen = 0;
    }
    uint64_t at = 0;
    for (uint32_t i = 0; bounce != NULL && at < (uint64_t)n; i++) // n is at most what fits
    {
        uint64_t part = iov[i].len < (uint64_t)n - at ? iov[i].len : (uint64_t)n - at;
        if (copy_to_user(iov[i].base, bounce + at, part) < 0)
            return -EFAULT;
        at += part;
    }
    if (copy_to_user(user_msg, &m, sizeof(m)) < 0)
        return -EFAULT;
    return n;
}

// n <= FD_MAX; fds is the kernel's copy
int64_t poll_fds(struct sys_pollfd *fds, uint64_t n, int64_t timeout_ms)
{
    struct file **files = kmalloc((n + 1) * sizeof(*files));
    for (uint64_t i = 0; i < n; i++)
        files[i] = fds[i].fd >= 0 ? fd_get(fds[i].fd) : NULL;
    int64_t ready = socket_poll(files, fds, n, timeout_ms);
    for (uint64_t i = 0; i < n; i++)
        if (files[i] != NULL)
            file_unref(files[i]);
    kfree(files);
    return ready;
}

static int64_t sys_poll(uint64_t user_fds, uint64_t n, int64_t timeout_ms)
{
    if (n > FD_MAX)
        return -EINVAL;
    struct sys_pollfd *fds = kmalloc((n + 1) * sizeof(*fds));
    int64_t ready = n > 0 ? copy_from_user(fds, user_fds, n * sizeof(fds[0])) : 0;
    if (ready == 0)
        ready = poll_fds(fds, n, timeout_ms);
    if (ready >= 0 && n > 0 && copy_to_user(user_fds, fds, n * sizeof(fds[0])) < 0)
        ready = -EFAULT;
    kfree(fds);
    return ready;
}

// ---- processes ----

static int64_t sys_execve(struct interrupt_frame *f, uint64_t user_path, uint64_t user_argv, uint64_t user_envp)
{
    char path[PATH_MAX];
    char *strings = kmalloc(ARGS_MAX_BYTES);
    char **argv = kmalloc((ARGS_MAX + 1) * sizeof(char *)), **envp = kmalloc((ARGS_MAX + 1) * sizeof(char *));
    size_t used = 0;

    int64_t err = copy_path_from_user(path, user_path);
    if (err == 0)
        err = copy_strings_from_user(argv, strings, &used, user_argv);
    if (err == 0)
        err = copy_strings_from_user(envp, strings, &used, user_envp);
    if (err == 0)
        err = process_execve(f, path, argv, envp);
    kfree(strings);
    kfree(argv);
    kfree(envp);
    return err;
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
        memcpy((void *)user_status, &status, sizeof(status)); // may be misaligned
        user_access_end();
    }
    return result;
}

static spinlock_t sleep_lock = SPINLOCK_INIT;
static struct waitq sleepers = WAITQ_INIT; // nanosleep's: only ever woken by their deadline or a signal

static int64_t sys_nanosleep(uint64_t ns, uint64_t user_left)
{
    if (user_left != 0 && !user_writable(user_left, sizeof(uint64_t)))
        return -EFAULT;
    uint64_t now = timer_ns();
    uint64_t end = ns > UINT64_MAX - now ? UINT64_MAX : now + ns;

    uint64_t flags = spin_lock_irqsave(&sleep_lock);
    while ((now = timer_ns()) < end && !signal_pending())
        wait_on_until(&sleepers, &sleep_lock, end); // the timer wakes it at end, not on a tick (M26b)
    spin_unlock_irqrestore(&sleep_lock, flags);

    if (now < end)
    {
        uint64_t left = end - now;
        if (user_left != 0 && copy_to_user(user_left, &left, sizeof(left)) < 0)
            return -EFAULT;
        return -EINTR;
    }
    return 0;
}

// ---- futexes (M26b) ----

// Waiters sleep in the bucket of their futex word. In shared memory that is its physical address, so threads of different
// processes meet too; in private memory the process and the address: after a fork the next write moves the word to a page of
// its own (copy on write), with the waiters asleep. A wake wakes all who wait for the word, however few it asks for.
#define FUTEX_BUCKETS 64
static struct {
    spinlock_t lock;
    struct waitq wq;
} futex_buckets[FUTEX_BUCKETS]; // all zero is an unlocked LOCK_ANY spinlock and an empty queue

static int64_t sys_futex(uint64_t addr, uint64_t op, uint64_t val, uint64_t timeout)
{
    if (addr % 4 != 0 || !user_readable(addr, 4))
        return -EFAULT;
    struct uspace *mem = &thread_current_process()->mem;
    uint64_t deadline = timeout == UINT64_MAX ? UINT64_MAX : timer_ns() + timeout;

    // the address space lock keeps the page where it is while it is read under the bucket's spinlock
    mutex_lock(&mem->lock);
    uint64_t e = vmm_user_entry(addr);
    if (!(e & PTE_PRESENT) || !(e & PTE_USER)) // another thread unmapped it just now
    {
        mutex_unlock(&mem->lock);
        return -EFAULT;
    }
    uint64_t phys = (e & PTE_ADDR) + addr % PAGE_SIZE;
    uint64_t key = e & PTE_SHARED ? phys : addr ^ (uint64_t)mem;
    uint32_t i = (uint32_t)((key >> 2) * 0x9E3779B97F4A7C15ULL >> 58); // the top 6 bits: FUTEX_BUCKETS
    spinlock_t *lock = &futex_buckets[i].lock;
    struct waitq *wq = &futex_buckets[i].wq;

    uint64_t flags = spin_lock_irqsave(lock);
    if (op == SYS_FUTEX_WAKE)
    {
        mutex_unlock(&mem->lock);
        wake_key(wq, key);
        spin_unlock_irqrestore(lock, flags);
        return 0;
    }
    if (op != SYS_FUTEX_WAIT)
    {
        mutex_unlock(&mem->lock);
        spin_unlock_irqrestore(lock, flags);
        return -EINVAL;
    }
    uint32_t word = *(volatile uint32_t *)PHYS_TO_VIRT(phys);
    mutex_unlock(&mem->lock);

    int64_t result = 0;
    if (word != (uint32_t)val)
        result = -EAGAIN;
    else if (signal_pending())
        result = -EINTR;
    else if (timer_ns() >= deadline)
        result = -ETIMEDOUT;
    else
    {
        // a waker changes the word before taking this lock, so it can't slip in between
        wait_on_key(wq, lock, deadline, key);
        if (signal_pending())
            result = -EINTR;
        else if (timer_ns() >= deadline)
            result = -ETIMEDOUT;
    }
    spin_unlock_irqrestore(lock, flags);
    return result;
}

static int64_t sys_ioctl(int64_t fd, uint64_t request, uint64_t arg)
{
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return -EBADF;
    if (request == 0x5421) // FIONBIO, for any file: O_NONBLOCK by another way
    {
        int32_t on;
        if (copy_from_user(&on, arg, sizeof(on)) < 0)
            return -EFAULT;
        f->flags = on ? f->flags | O_NONBLOCK : f->flags & ~(uint32_t)O_NONBLOCK;
        return 0;
    }
    if (f->ops->ioctl == NULL)
        return -ENOTTY;
    user_access_begin(); // arg may point at the user's memory; each request checks it
    int64_t r = f->ops->ioctl(f, request, arg);
    user_access_end();
    return r;
}

// make test's check that processes share the page cache's pages (M26c)
static int64_t sys_page_phys(uint64_t addr)
{
    if (current_cred()->euid != 0 || thread_current_process()->own_root)
        return -EPERM;
    struct uspace *mem = &thread_current_process()->mem;
    if (addr >= USER_LIMIT || uspace_fault(mem, addr, false, false) != FAULT_OK)
        return -EFAULT;
    return (int64_t)(vmm_user_entry(addr) & 0x000FFFFFFFFFF000ULL);
}

static int64_t sys_reboot(uint64_t cmd)
{
    if (current_cred()->euid != 0 || thread_current_process()->own_root) // M60a: a container's root is not the machine's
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

static int64_t sys_clock_set(uint64_t clock, int64_t ns)
{
    if (clock != CLOCK_REALTIME || ns < 0)
        return -EINVAL;
    if (current_cred()->euid != 0 || thread_current_process()->own_root)
        return -EPERM;
    rtc_set_realtime_ns((uint64_t)ns);
    return 0;
}

// called from syscall_entry with interrupts enabled; the result goes into f->rax
// ---- the system call filter (M38a) ----

struct sysfilter {
    int refs;                   // the processes using it, and the newer filter of each of them
    struct sys_filter f;
    struct sysfilter *prev;     // the filter installed before it, which still applies
    // a Linux program's (seccomp): it judges by these instead of f. A chain has one kind only: a program under a filter
    // starts no program of the other kind (load_program), whose call numbers mean something else
    uint32_t nbpf;
    struct bpf_insn bpf[];
};

bool sysfilter_is_linux(const struct sysfilter *s)
{
    return s->nbpf != 0;
}

struct sysfilter *sysfilter_ref(struct sysfilter *s)
{
    if (s != NULL)
        __atomic_fetch_add(&s->refs, 1, __ATOMIC_RELAXED);
    return s;
}

void sysfilter_put(struct sysfilter *s)
{
    while (s != NULL && __atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL) == 0)
    {
        struct sysfilter *prev = s->prev;
        kfree(s);
        s = prev;
    }
}

static void filter_install(struct process *p, struct sysfilter *s)
{
    s->refs = 1;
    s->prev = __atomic_load_n(&p->filter, __ATOMIC_ACQUIRE);
    while (!__atomic_compare_exchange_n(&p->filter, &s->prev, s, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        ; // another thread installed one meanwhile: that one stays
}

static int64_t sys_filter(uint64_t user)
{
    struct process *p = thread_current_process();
    if (!p->no_new_privs && p->cred.euid != 0)
        return -EACCES; // else a filter could make a setuid program fail where it doesn't expect to
    struct sysfilter *s = kmalloc(sizeof(*s));
    if (copy_from_user(&s->f, user, sizeof(s->f)) < 0 || s->f.action > SYS_FILTER_EPERM || s->f.nioctl > 16)
    {
        kfree(s);
        return -EINVAL;
    }
    s->nbpf = 0;
    filter_install(p, s);
    return 0;
}

// seccomp(SECCOMP_SET_MODE_FILTER): one more filter for the calling Linux program
// shortcut: it is the whole process's, as with SECCOMP_FILTER_FLAG_TSYNC, where Linux filters the calling thread alone
// without that flag; keep filters by thread when a program wants its threads apart
int64_t sys_seccomp_filter(uint64_t user_prog)
{
    struct process *p = thread_current_process();
    struct { uint16_t n, pad[3]; uint64_t insns; } prog;
    if (p->mem.compat)
        return -EINVAL; // shortcut: struct sock_fprog is another one for a 32-bit program
    if (copy_from_user(&prog, user_prog, sizeof(prog)) < 0)
        return -EFAULT;
    if (prog.n == 0 || prog.n > BPF_MAX)
        return -EINVAL;
    if (!p->no_new_privs && p->cred.euid != 0)
        return -EACCES; // as in sys_filter
    uint32_t total = prog.n;
    for (const struct sysfilter *s = p->filter; s != NULL; s = s->prev)
        total += s->nbpf + 4;
    if (total > 32768) // Linux's limit: every call runs them all
        return -ENOMEM;
    size_t bytes = prog.n * sizeof(struct bpf_insn);
    struct sysfilter *s = kmalloc(sizeof(*s) + bytes);
    int64_t err = copy_from_user(s->bpf, prog.insns, bytes);
    if (err == 0 && !bpf_valid(s->bpf, prog.n))
        err = -EINVAL;
    if (err < 0)
    {
        kfree(s);
        return err;
    }
    s->nbpf = prog.n;
    filter_install(p, s);
    return 0;
}

// what a Linux program's filters make of the call in f: the strictest answer, of equal ones the newest filter's
static uint32_t seccomp_judge(const struct sysfilter *s, const struct interrupt_frame *f, const uint64_t a[6])
{
    struct seccomp_data d = { .nr = (int32_t)f->FRAME_NR, .arch = thread_current_process()->mem.compat ? AUDIT_ARCH_I386 : AUDIT_ARCH_X86_64, .ip = f->FRAME_PC };
    memcpy(d.args, a, sizeof(d.args));
    uint32_t answer = SECCOMP_ALLOW;
    for (; s != NULL; s = s->prev)
    {
        uint32_t r = bpf_run(s->bpf, &d);
        if ((int32_t)(r & SECCOMP_ACTION) < (int32_t)(answer & SECCOMP_ACTION))
            answer = r;
    }
    return answer;
}

static int64_t sys_paths(uint64_t user)
{
    struct process *p = thread_current_process();
    struct sys_paths s;
    char path[PATH_MAX];
    if (!p->no_new_privs && p->cred.euid != 0)
        return -EACCES;
    if (p->paths != NULL)
        return -EPERM; // a second list could open what the first closed
    if (copy_from_user(&s, user, sizeof(s)) < 0)
        return -EFAULT;
    if (s.nclosed > 32 || s.nread > 32 || s.nopen > 32 || s.nclosed + s.nread + s.nopen > 32)
        return -EINVAL;
    struct pathrules *r = kmalloc(sizeof(*r));
    r->nclosed = r->nread = r->nopen = 0;
    for (uint32_t i = 0; i < s.nclosed + s.nread + s.nopen; i++)
    {
        int64_t err = copy_path_from_user(path, (uint64_t)s.path[i]);
        if (err < 0)
        {
            pathrules_free(r);
            return err;
        }
        struct vnode *v = vfs_lookup(path);
        if (v == NULL)
            continue;
        if (i < s.nclosed)
            r->closed[r->nclosed++] = v;
        else
        {
            r->open[r->nopen++] = v;
            r->nread += i < s.nclosed + s.nread;
        }
    }
    __atomic_store_n(&p->paths, r, __ATOMIC_RELEASE);
    return 0;
}

static int64_t sys_paths_add(int64_t fd)
{
    struct process *p = thread_current_process();
    AUTO_FILE struct file *f = fd_get(fd);
    return f == NULL ? -EBADF : p->paths == NULL || f->vnode == NULL ? -EINVAL : pathrules_add(p->paths, f->vnode);
}

// whether every filter in the chain allows call nr with these arguments; if not, *action is the refusing one's
static bool filter_allows(const struct sysfilter *s, uint64_t nr, uint64_t a2, uint32_t *action)
{
    if (nr == SYS_EXIT || nr == SYS_THREAD_EXIT || nr == SYS_SIGRETURN)
        return true;
    for (; s != NULL; s = s->prev)
    {
        bool ok = nr < 128 && (s->f.allow[nr / 64] >> (nr % 64) & 1);
        if (ok && nr == SYS_OPEN && (s->f.rules & SYS_FILTER_OPEN_RDONLY))
            ok = (a2 & O_ACCMODE) == 0 && !(a2 & (O_CREAT | O_TRUNC));
        if (ok && nr == SYS_IOCTL && (s->f.rules & SYS_FILTER_IOCTLS))
        {
            ok = false;
            for (uint32_t i = 0; i < s->f.nioctl; i++)
                ok |= s->f.ioctl[i] == (uint32_t)a2;
        }
        if (!ok)
        {
            *action = s->f.action;
            return false;
        }
    }
    return true;
}

static void fd_used(int64_t fd, int16_t how)
{
    if (!epoll_edges())
        return;
    AUTO_FILE struct file *f = fd_get(fd);
    if (f != NULL)
        epoll_used(f, how);
}

int64_t syscall_native(struct interrupt_frame *f, uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    struct uspace *mem = &thread_current_process()->mem;
    int64_t result;

    switch (nr)
    {
        case SYS_EXIT:        process_exit(W_EXITCODE(a1));
        case SYS_THREAD_EXIT: process_thread_exit(W_EXITCODE(0));
        case SYS_CLONE:       result = process_clone(f, a1, a2, 0, 0, NULL); break;
        case SYS_FUTEX:       result = sys_futex(a1, a2, a3, a4); break;
        case SYS_GETTID:      result = process_gettid(); break;
        case SYS_SIGALTSTACK: result = sys_sigaltstack(a1, a2, f->FRAME_SP); break;
        case SYS_SIGWAIT:     result = process_sigwait(a1, a2); break;
        case SYS_TGKILL:      result = process_tgkill(a1, a2, (int)a3); break;
        case SYS_WRITE:       result = sys_write(a1, a2, a3); break;
        case SYS_NANOSLEEP:   result = sys_nanosleep(a1, a2); break;
        case SYS_REBOOT:      result = sys_reboot(a1); break;
        case SYS_READ:        result = sys_read(a1, a2, a3); break;
        case SYS_FORK:        result = process_fork(f, 0, 0, false); break;
        case SYS_EXECVE:      result = sys_execve(f, a1, a2, a3); break;
        case SYS_WAITPID:     result = sys_waitpid(a1, a2, a3); break;
        case SYS_OPEN:        result = sys_open(a1, a2, a3); break;
        case SYS_CLOSE:       result = sys_close(a1); break;
        case SYS_PIPE:        result = sys_pipe(a1, a2); break;
        case SYS_DUP:         result = sys_dup(a1); break;
        case SYS_DUP2:        result = sys_dup2(a1, a2, a3); break;
        case SYS_FSTAT:       result = sys_fstat(a1, a2); break;
        case SYS_STAT:        result = sys_stat(a1, a2, true); break;
        case SYS_LSTAT:       result = sys_stat(a1, a2, false); break;
        case SYS_LINK:        result = sys_link(a1, a2); break;
        case SYS_SYMLINK:     result = sys_symlink(a1, a2); break;
        case SYS_READLINK:    result = sys_readlink(a1, a2, a3); break;
        case SYS_SYNC: // fsync too
            if (!ext2_sync()) // a commit has written all there was
                block_sync();
            result = 0;
            break;
        case SYS_PAGE_PHYS:   result = sys_page_phys(a1); break;
        case SYS_IOCTL:       result = sys_ioctl((int64_t)a1, a2, a3); break;
        case SYS_SETSID:      result = process_setsid(); break;
        case SYS_GETSID:      result = process_getsid((int64_t)a1); break;
        case SYS_SOCKETPAIR:  result = sys_socketpair(a1, a2, a3, a4); break;
        case SYS_SENDMSG:     result = sys_sendmsg(a1, a2, a3); break;
        case SYS_RECVMSG:     result = sys_recvmsg(a1, a2, a3); break;
        case SYS_MKDIR:       result = sys_mkdir(a1, a2); break;
        case SYS_UNLINK:      result = sys_unlink(a1, a2); break;
        case SYS_FTRUNCATE:   result = sys_ftruncate(a1, (int64_t)a2); break;
        case SYS_SEEK:        result = sys_seek(a1, (int64_t)a2, a3); break;
        case SYS_READDIR:     result = sys_readdir(a1, a2); break;
        case SYS_KILL:        result = process_kill(a1, (int)a2); break;
        case SYS_SIGACTION:   result = sys_sigaction(a1, a2, a3); break;
        case SYS_SIGPROCMASK: result = sys_sigprocmask(a1, a2, a3); break;
        case SYS_SIGRETURN:   process_sigreturn(f); result = (int64_t)f->FRAME_RET; break; // keeps the restored one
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
        case SYS_ACCEPT:      result = sys_accept(a1, a2, a3, 0); break;
        case SYS_ACCEPT4:     result = sys_accept(a1, a2, a3, a4); break;
        case SYS_EPOLL_CREATE: result = sys_epoll_create(a1); break;
        case SYS_EPOLL_CTL:   result = sys_epoll_ctl(a1, a2, a3, a4); break;
        case SYS_EPOLL_WAIT:  result = sys_epoll_wait(a1, a2, a3, (int64_t)a4); break;
        case SYS_EVENTFD:     result = sys_eventfd(a1, a2); break;
        case SYS_SETSOCKOPT:  result = sys_sockopt(a1, true, a2, a3, a4, a5); break;
        case SYS_GETSOCKOPT:  result = sys_sockopt(a1, false, a2, a3, a4, a5); break;
        case SYS_SENDTO:      result = sys_sendto(a1, a2, a3, a4, a5, a6); break;
        case SYS_RECVFROM:    result = sys_recvfrom(a1, a2, a3, a4, a5, a6); break;
        case SYS_SHUTDOWN:    result = sys_shutdown(a1, a2); break;
        case SYS_GETSOCKNAME: result = sys_sockname(a1, a2, a3, false); break;
        case SYS_GETPEERNAME: result = sys_sockname(a1, a2, a3, true); break;
        case SYS_POLL:        result = sys_poll(a1, a2, (int32_t)a3); break;
        case SYS_MMAP:        result = sys_mmap(a1, a2, a3, a4, (int64_t)a5, (int64_t)a6); break;
        case SYS_MUNMAP:      result = uspace_munmap(mem, a1, a2); break;
        case SYS_MPROTECT:    result = uspace_mprotect(mem, a1, a2, a3); break;
        case SYS_BRK:         result = (int64_t)uspace_brk(mem, a1); break;
        case SYS_SET_FS_BASE: result = sys_set_fs_base(a1); break;
        case SYS_CLOCK_GET:   result = sys_clock_get(a1); break;
        case SYS_CLOCK_SET:   result = sys_clock_set(a1, (int64_t)a2); break;
        case SYS_GETUID:      result = current_cred()->ruid; break;
        case SYS_GETEUID:     result = current_cred()->euid; break;
        case SYS_GETGID:      result = current_cred()->rgid; break;
        case SYS_GETEGID:     result = current_cred()->egid; break;
        case SYS_SETUID:      result = process_setuid(a1); break;
        case SYS_SETGID:      result = process_setgid(a1); break;
        case SYS_SETEUID:     result = process_seteuid(a1); break;
        case SYS_SETEGID:     result = process_setegid(a1); break;
        case SYS_SETGROUPS:   result = sys_setgroups(a1, a2); break;
        case SYS_GETGROUPS:   result = sys_getgroups(a1, a2); break;
        case SYS_SHMGET:      result = sysvshm_get((int64_t)(int32_t)a1, a2, a3); break;
        case SYS_SHMAT:       result = sysvshm_at(a1, a2, a3); break;
        case SYS_SHMDT:       result = sysvshm_dt(a1); break;
        case SYS_SHMCTL:      result = sys_shmctl(a1, a2, a3); break;
        case SYS_CHMOD:       result = sys_chmod(a1, a2); break;
        case SYS_CHOWN:       result = sys_chown(a1, a2, a3); break;
        case SYS_UTIMENS:     result = sys_utimens(a1, a2, a3); break;
        case SYS_INOTIFY_INIT: result = (a1 & ~(uint64_t)(SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC)) ? -EINVAL
                                        : fd_install(inotify_new(a1 & SYS_SOCK_NONBLOCK), a1 & SYS_SOCK_CLOEXEC); break;
        case SYS_INOTIFY_ADD: result = sys_inotify_add((int64_t)a1, a2, a3); break;
        case SYS_INOTIFY_RM:  result = sys_inotify_rm((int64_t)a1, (int64_t)a2); break;
        case SYS_UNSHARE:     result = process_unshare(a1); break;
        case SYS_PIVOT_ROOT:  result = sys_pivot_root(a1, a2); break;
        case SYS_LOGIN:       result = process_login(a1, a2, a3); break;
        case SYS_UMASK:       result = sys_umask(a1); break;
        case SYS_TTY_ECHO:    result = tty_echo((int64_t)a1 < 0 ? -1 : a1 != 0); break;
        case SYS_CHDIR:       result = sys_chdir(a1); break;
        case SYS_GETCWD:      result = sys_getcwd(a1, a2); break;
        case SYS_RENAME:      result = sys_rename(a1, a2); break;
        case SYS_ACCESS:      result = sys_access(a1, a2); break;
        case SYS_FCNTL:       result = sys_fcntl(a1, a2, a3); break;
        case SYS_PREAD:       result = sys_pread_pwrite(a1, a2, a3, (int64_t)a4, false); break;
        case SYS_PWRITE:      result = sys_pread_pwrite(a1, a2, a3, (int64_t)a4, true); break;
        case SYS_GETRANDOM:   result = sys_getrandom(a1, a2); break;
        case SYS_SHM:         result = sys_shm(a1); break;
        case SYS_NO_NEW_PRIVS: thread_current_process()->no_new_privs = true; result = 0; break;
        case SYS_FILTER:      result = sys_filter(a1); break;
        case SYS_FDPATH:      result = sys_fdpath(a1, a2, a3); break;
        case SYS_MOUNT:       result = sys_mount(a1, a2, true); break;
        case SYS_UMOUNT:      result = sys_mount(0, a1, false); break;
        case SYS_BIND_DIR:    result = sys_bind_dir(a1, a2); break;
        case SYS_FUSE_MOUNT:  result = sys_fuse_mount((int64_t)a1, a2, a3, a4); break;
        case SYS_OVERLAY:     result = sys_overlay(a1, a2, a3); break;
        case SYS_GROUP:       result = sys_group(a1, a2, a3, a4); break;
        case SYS_TIMERFD:     result = linux_timerfd(a1, a2); break;
        case SYS_TIMERFD_SET: result = linux_timerfd_set((int64_t)a1, a2 & 1, a3, a4); break;
        case SYS_TIMERFD_GET: result = linux_timerfd_get((int64_t)a1, a2); break;
        case SYS_ITIMER:      result = linux_itimer(a1, a2); break;
        case SYS_STATFS:      result = linux_statfs(a1, (int32_t)a2, a3); break;
        case SYS_SWAP:        result = sys_swap(a1); break;
        case SYS_PATHS:       result = sys_paths(a1); break;
        case SYS_PATHS_ADD:   result = sys_paths_add((int32_t)a1); break;
        case SYS_CPU_TIME:    result = process_cpu_time((int32_t)a1); break;
        case SYS_PPOLL:       process_mask_call(a4); result = sys_poll(a1, a2, (int32_t)a3); break;
        case SYS_MSYNC:       result = uspace_msync(&thread_current_process()->mem, a1, a2); break;
        case SYS_EFIVAR:      result = sys_efivar(a1, a2); break;
        case SYS_GETXATTR:    result = sys_xattr(a1, (int32_t)a2, a3, a4, a5, a6, false); break;
        case SYS_SETXATTR:    result = sys_xattr(a1, (int32_t)a2, a3, a4, a5, a6, true); break;
        case SYS_MLOCK:       result = sys_mlock(mem, a1, a2, a3); break;
        case SYS_MACHINE:     result = a1 == 0 ? (int64_t)sched_cpus() : a1 == 1 ? (int64_t)pmm_usable_pages()
                                     : a1 == 2 ? (int64_t)pmm_free_pages() : -EINVAL; break;
        case SYS_RLIMIT:      result = sys_rlimit(a1, a2, a3); break;
        case SYS_FLOCK:       result = sys_flock((int64_t)a1, a2); break;
        case SYS_PTRACE:      result = process_ptrace((int64_t)a1, (int64_t)a2, a3, a4); break;
        default:              result = -ENOSYS; break;
    }
    if (nr == SYS_READ || nr == SYS_RECVFROM || nr == SYS_RECVMSG || nr == SYS_ACCEPT || nr == SYS_ACCEPT4)
        fd_used((int64_t)a1, SYS_POLLIN);
    else if (((nr == SYS_WRITE || nr == SYS_SENDTO) && result < (int64_t)a3) || nr == SYS_SENDMSG)
        fd_used((int64_t)a1, SYS_POLLOUT);
    return result;
}

void syscall_dispatch(struct interrupt_frame *f)
{
    struct thread_user *thread = thread_user(thread_current());
    uint64_t a[6];
    frame_args(f, a); // before a result can take the place of the first (aarch64)
    thread->orig_rax = (int64_t)f->FRAME_NR;
    __atomic_store_n(&thread->npins, 0, __ATOMIC_RELEASE);
    if (thread->tracer != NULL)
    {
        f->FRAME_RET = (uint64_t)-ENOSYS; // what a tracer sees at entry, as on Linux
        process_trace_syscall(f);
        frame_args(f, a);
        f->FRAME_NR = (uint64_t)thread->orig_rax; // it may have changed the call; the filter below judges what it is now
    }
    uint64_t syscall_nr = f->FRAME_NR;
    process_take_dirs();

    struct sysfilter *filter = __atomic_load_n(&thread_current_process()->filter, __ATOMIC_ACQUIRE);
    uint32_t action = SYS_FILTER_KILL;
    bool allowed = true;
    int64_t refused = -EPERM;
    if (filter != NULL && !sysfilter_is_linux(filter))
        allowed = filter_allows(filter, syscall_nr, a[1], &action);
    else if (filter != NULL)
    {
        uint32_t answer = seccomp_judge(filter, f, a), data = answer & ~SECCOMP_ACTION;
        allowed = (answer & SECCOMP_ACTION) == SECCOMP_ALLOW || (answer & SECCOMP_ACTION) == SECCOMP_LOG;
        switch (answer & SECCOMP_ACTION)
        {
            case SECCOMP_ERRNO:
                action = SYS_FILTER_EPERM;
                refused = -(int64_t)(data < 4095 ? data : 4095);
                break;
            case SECCOMP_TRACE: case SECCOMP_USER_NOTIF: // nobody listens
                action = SYS_FILTER_EPERM;
                refused = -ENOSYS;
                break;
            case SECCOMP_TRAP: // SIGSYS, whose handler sees the call as it was made and puts its result into the registers
            {
                struct sys_siginfo info = { .signo = SIGSYS, .err = (int32_t)data, .code = 1, .addr = f->FRAME_PC,
                                            .pad = { (int32_t)syscall_nr, (int32_t)(thread_current_process()->mem.compat ? AUDIT_ARCH_I386 : AUDIT_ARCH_X86_64) } };
                thread->orig_rax = -1;
                thread->fault_info = &info;
                bool handled = signal_fault(f, SIGSYS, info.code, info.addr);
                thread->fault_info = NULL;
                if (handled)
                    return;
                break; // no handler, or a blocked signal: it dies of it
            }
        }
    }
    if (!allowed)
    {
        if (action == SYS_FILTER_KILL) // shortcut: SECCOMP_KILL_THREAD ends the whole process too
        {
            kprintf("[%s killed: system call %lu is not allowed by its filter]\n", thread_current_name(), syscall_nr);
            process_exit(W_SIGNALED(SIGSYS));
        }
        f->FRAME_RET = thread_current_process()->mem.compat ? (uint32_t)refused : (uint64_t)refused;
        process_trace_syscall(f);
        signal_deliver(f);
        thread->orig_rax = -1;
        return;
    }

    bool linux_abi = thread_current_process()->mem.linux_abi; // before the call: execve may change it
    bool compat = thread_current_process()->mem.compat;
    int64_t result = compat != frame_is_32bit(f) ? -ENOSYS // int 0x80 in a 64-bit program, syscall in a 32-bit one
                   : compat ? syscall_linux32(f) : linux_abi ? syscall_linux(f) : syscall_native(f, syscall_nr, a[0], a[1], a[2], a[3], a[4], a[5]);
    f->FRAME_RET = compat ? (uint32_t)result : (uint64_t)result;
    process_trace_syscall(f);
    // as on Linux, a handler with SA_RESTART resumes these calls; poll, sleeps and futex waits say EINTR
    uint64_t nr = f->FRAME_RET == (compat ? (uint32_t)-EINTR : (uint64_t)-EINTR) ? (uint64_t)syscall_nr : UINT64_MAX;
    bool restartable = nr == SYS_READ || nr == SYS_WRITE || nr == SYS_WAITPID || nr == SYS_OPEN || nr == SYS_ACCEPT
                       || nr == SYS_ACCEPT4 || nr == SYS_SENDTO || nr == SYS_RECVFROM || nr == SYS_SENDMSG
                       || nr == SYS_RECVMSG || nr == SYS_IOCTL || nr == SYS_FCNTL || nr == SYS_PREAD || nr == SYS_PWRITE
                       || nr == SYS_FLOCK;
    if (linux_abi)
        restartable = compat ? linux32_restartable(nr) : linux_restartable(nr);
    thread_user(thread_current())->restart_nr = restartable ? (int64_t)nr : -1;
    thread_user(thread_current())->trace_nr = (int64_t)nr;
    signal_deliver(f); // a signal that arrived during the call: its handler runs (or the process ends) now
    if (thread_user(thread_current())->restart_always) // another thread took the signal
        frame_restart(f, (uint64_t)syscall_nr);
    thread_user(thread_current())->restart_always = false;
    thread_user(thread_current())->restart_nr = thread_user(thread_current())->trace_nr = -1;
    process_mask_restore(); // no handler took the call's own signal mask (ppoll, sigsuspend) with it
    thread->orig_rax = -1;
}
