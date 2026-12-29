// /proc (M26f). The fixed entries are static vnodes; a process's directory and its status file
// are made at lookup and freed at their last put. Every read makes the whole text afresh (it is
// short) and returns the part at the offset.
#include <stdint.h>
#include <stdbool.h>
#include "fs/procfs.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/profile.h"
#include "drivers/mirror.h"
#include "core/sched.h"
#include "core/syscall_impl.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/swap.h"
#include "net/firewall.h"
#include "net/net.h"
#include "net/socket.h"

#define TEXT_MAX (16 * 1024) // the socket list with all 128 of them

enum kind { ROOT, NET, MEMINFO, MOUNTS, RESOLV, CMDLINE, NETSTATUS, NETCONFIG, FIREWALL, SOCKETS, PROFILE, MIRRORS, STAT, PID_DIR, PID_STATUS, PID_STAT, PID_TASK, PID_FDS, PID_FDINFO, PID_FD, PID_EXE, PID_CWD, PID_MAPS, PID_MEM, PID_AUXV };

struct proc_node {
    struct vnode vn;
    enum kind kind;
    int64_t pid; // PID_*
    int64_t tid; // PID_DIR and PID_STAT: the thread whose number the path has
};

static const struct vnode_ops dir_ops, file_ops;
static uint32_t devno;
static struct proc_node root, net, meminfo, mounts, resolv, cmdline, netstatus, netconfig, firewall, sockets, profile, mirrors, stat;

static struct proc_node *node_of(struct vnode *v)
{
    return (struct proc_node *)v;
}

static void node_init(struct proc_node *n, enum kind kind, int64_t pid, uint64_t ino)
{
    bool dir = kind == ROOT || kind == NET || kind == PID_DIR || kind == PID_TASK || kind == PID_FDS || kind == PID_FDINFO;
    *n = (struct proc_node){ .kind = kind, .pid = pid };
    n->vn = (struct vnode){ .type = dir ? VFS_DIR : VFS_FILE, .mode = dir ? 0555 : 0444, .dev = devno,
                            .ino = ino, .nlink = dir ? 2 : 1, .refs = 1, .ops = dir ? &dir_ops : &file_ops };
}

static struct vnode *pid_node(enum kind kind, int64_t pid, uint32_t uid)
{
    struct proc_node *n = kmalloc(sizeof(*n));
    node_init(n, kind, pid, 1000 + (uint64_t)pid * 16 + (kind - PID_DIR));
    if (kind == PID_EXE || kind == PID_CWD)
    {
        n->vn.type = VFS_LINK;
        n->vn.mode = 0777;
    }
    if (kind >= PID_MAPS) // the user's own; reading and writing ask process.c too (may the caller trace it)
    {
        n->vn.mode = kind == PID_MEM ? 0600 : 0400;
        n->vn.uid = uid;
    }
    return &n->vn;
}

static void proc_put(struct vnode *v)
{
    struct proc_node *n = node_of(v);
    if (n->kind >= PID_DIR && __atomic_sub_fetch(&v->refs, 1, __ATOMIC_ACQ_REL) == 0)
        kfree(n);
}

// the live processes, in a buffer the caller frees
static int snapshot(struct process_info **out)
{
    *out = kmalloc(PROCESS_INFO_MAX * sizeof(**out));
    return process_snapshot(*out, PROCESS_INFO_MAX);
}

static bool find(int64_t pid, struct process_info *info)
{
    struct process_info *all;
    int n = snapshot(&all);
    bool found = false;
    for (int i = 0; i < n && !found; i++)
        if (all[i].pid == pid)
        {
            *info = all[i];
            found = true;
        }
    kfree(all);
    return found;
}

static bool name_is(const char *name, size_t len, const char *want)
{
    return strlen(want) == len && memcmp(name, want, len) == 0;
}

// The directory of the process or thread called name; of: only a thread of this process (/proc/PID/task), or 0
// shortcut: a thread's directory is its process's but for the state in stat; when ps should list threads, give it the thread's own time
static struct vnode *number_lookup(const char *name, size_t len, int64_t of)
{
    int64_t id = 0;
    for (size_t i = 0; i < len; i++)
    {
        if (name[i] < '0' || name[i] > '9' || id > INT64_MAX / 10 - 9)
            return NULL;
        id = id * 10 + (name[i] - '0');
    }
    struct process_info info;
    int64_t owner = process_thread_owner(id, NULL);
    if (owner < 0)
        owner = id; // a zombie has no threads
    if (id <= 0 || (of != 0 && of != owner) || !find(owner, &info))
        return NULL;
    struct vnode *v = pid_node(PID_DIR, owner, 0);
    node_of(v)->tid = id;
    return v;
}

// The caller's descriptor called name, in /proc/self/fd. shortcut: it shows whether the descriptor is a directory, a file or
// something else and can't be opened or read as a link: that would open again for writing what was passed on for reading only
static struct vnode *fd_lookup(const char *name, size_t len)
{
    int64_t fd = 0;
    for (size_t i = 0; i < len; i++)
    {
        if (name[i] < '0' || name[i] > '9' || i > 8)
            return NULL;
        fd = fd * 10 + (name[i] - '0');
    }
    AUTO_FILE struct file *f = fd_get(fd);
    if (f == NULL)
        return NULL;
    struct vnode *v = pid_node(PID_FD, thread_current_process()->pid, 0);
    v->type = f->type == SYS_STAT_DIR ? VFS_DIR : f->vnode != NULL ? VFS_FILE : VFS_SOCK;
    v->mode = 0;
    return v;
}

static struct vnode *proc_lookup(struct vnode *dir, const char *name, size_t len)
{
    struct proc_node *d = node_of(dir);
    if (d->kind == NET)
        return name_is(name, len, "resolv.conf") ? &resolv.vn : name_is(name, len, "status") ? &netstatus.vn : name_is(name, len, "config") ? &netconfig.vn
             : name_is(name, len, "firewall") ? &firewall.vn : name_is(name, len, "sockets") ? &sockets.vn : NULL;
    if (d->kind == PID_DIR)
    {
        struct process_info info;
        if (name_is(name, len, "status"))
            return pid_node(PID_STATUS, d->pid, 0);
        if (name_is(name, len, "stat"))
        {
            struct vnode *v = pid_node(PID_STAT, d->pid, 0);
            node_of(v)->tid = d->tid != 0 ? d->tid : d->pid; // 0: /proc/self
            return v;
        }
        if (name_is(name, len, "task"))
        {
            struct vnode *v = pid_node(PID_TASK, d->pid, 0);
            v->nlink = 2 + (find(d->pid, &info) ? info.nthreads : 0); // a directory each: how Chromium counts its threads
            return v;
        }
        if (name_is(name, len, "fd") && d->pid == thread_current_process()->pid)
            return pid_node(PID_FDS, d->pid, 0);
        if (name_is(name, len, "fdinfo")) // shortcut: always empty; Chromium's sandbox makes it its root for that
            return pid_node(PID_FDINFO, d->pid, 0);
        enum kind kind = name_is(name, len, "maps") ? PID_MAPS : name_is(name, len, "mem") ? PID_MEM : name_is(name, len, "auxv") ? PID_AUXV
                       : name_is(name, len, "exe") ? PID_EXE : name_is(name, len, "cwd") ? PID_CWD : ROOT;
        return kind != ROOT && find(d->pid, &info) ? pid_node(kind, d->pid, info.uid) : NULL;
    }
    if (d->kind == PID_TASK)
        return number_lookup(name, len, d->pid);
    if (d->kind == PID_FDS)
        return d->pid == thread_current_process()->pid ? fd_lookup(name, len) : NULL;
    if (d->kind == PID_FDINFO || d->kind == PID_FD)
        return NULL;
    if (name_is(name, len, "meminfo"))
        return &meminfo.vn;
    if (name_is(name, len, "mounts"))
        return &mounts.vn;
    if (name_is(name, len, "profile"))
        return &profile.vn;
    if (name_is(name, len, "mirrors"))
        return &mirrors.vn;
    if (name_is(name, len, "stat"))
        return &stat.vn;
    if (name_is(name, len, "cmdline"))
        return &cmdline.vn;
    if (name_is(name, len, "net"))
        return &net.vn;
    if (name_is(name, len, "self")) // the caller's own directory (not listed, as on Linux it is a link)
        return pid_node(PID_DIR, thread_current_process()->pid, 0);

    return number_lookup(name, len, 0);
}

static int proc_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    struct proc_node *d = node_of(dir);
    static const char *const fixed[] = { "meminfo", "mounts", "net", "cmdline", "profile", "mirrors", "stat" };
    const char *name = NULL;
    uint32_t type = VFS_FILE;
    if (d->kind == NET)
        name = index == 0 ? "resolv.conf" : index == 1 ? "status" : index == 2 ? "config" : index == 3 ? "firewall" : index == 4 ? "sockets" : NULL;
    else if (d->kind == PID_DIR)
    {
        static const char *const files[] = { "status", "maps", "mem", "auxv", "exe", "task", "stat", "cwd", "fdinfo", "fd" };
        name = index < (d->pid == thread_current_process()->pid ? 10 : 9) ? files[index] : NULL;
        type = index == 5 || index > 7 ? VFS_DIR : index == 4 || index == 7 ? VFS_LINK : VFS_FILE;
    }
    else if (d->kind == PID_TASK)
    {
        int64_t tid = process_thread_at(d->pid, index);
        if (tid < 0)
            return -1;
        ksnprintf(out->name, sizeof(out->name), "%ld", tid);
        out->type = VFS_DIR;
        return 0;
    }
    else if (d->kind == PID_FDS)
    {
        // index is a descriptor to start from, so that one closed meanwhile hides no other
        const struct process *p = thread_current_process();
        for (int64_t fd = (int64_t)index; d->pid == p->pid && fd < p->fd_cap; fd++)
        {
            AUTO_FILE struct file *f = fd_get(fd);
            if (f == NULL)
                continue;
            ksnprintf(out->name, sizeof(out->name), "%ld", fd);
            out->type = f->type == SYS_STAT_DIR ? VFS_DIR : f->vnode != NULL ? VFS_FILE : VFS_SOCK;
            out->next = (uint64_t)fd + 1;
            return 0;
        }
    }
    else if (d->kind == PID_FDINFO || d->kind == PID_FD)
        ;
    else if (index < 7)
    {
        name = fixed[index];
        type = index == 2 ? VFS_DIR : VFS_FILE;
    }
    else
    {
        // shortcut: a process that comes or goes between two calls shifts the rest of the list
        // by one (an entry skipped or seen twice); keep the last pid in the open file if ps minds
        struct process_info *all;
        int n = snapshot(&all);
        if (index - 7 < (uint64_t)n)
            ksnprintf(out->name, sizeof(out->name), "%ld", all[index - 7].pid);
        kfree(all);
        if (index - 7 >= (uint64_t)n)
            return -1;
        out->type = VFS_DIR;
        return 0;
    }
    if (name == NULL)
        return -1;
    memcpy(out->name, name, strlen(name) + 1);
    out->type = type;
    return 0;
}

static size_t render(struct proc_node *n, char *buf, size_t size)
{
    switch (n->kind)
    {
        case MEMINFO:
            // MemAvailable: what programs can still get; the caches that would give memory back are not counted
            return ksnprintf(buf, size, "MemTotal: %lu kB\nMemFree: %lu kB\nMemAvailable: %lu kB\nSwapTotal: %lu kB\nSwapFree: %lu kB\n"
                             "Zswap: %lu kB\nZswapped: %lu kB\n", // Linux's names: compressed in memory, and what that was before
                             pmm_usable_pages() * (PAGE_SIZE / 1024), pmm_free_pages() * (PAGE_SIZE / 1024), pmm_free_pages() * (PAGE_SIZE / 1024),
                             swap_total_pages() * (PAGE_SIZE / 1024), swap_free_pages() * (PAGE_SIZE / 1024),
                             swap_pool_pages() * (PAGE_SIZE / 1024), swap_packed_pages() * (PAGE_SIZE / 1024));
        case MOUNTS:
            return vfs_format_mounts(buf, size);
        case NETSTATUS:
            return net_format_status(buf, size);
        case NETCONFIG:
            return net_format_cards(buf, size);
        case FIREWALL:
            return firewall_format(buf, size);
        case SOCKETS:
            return socket_format(buf, size);
        case RESOLV:
            return net_format_resolv(buf, size);
        case PROFILE:
            return profile_format(buf, size);
        case STAT:
            return sched_format_stat(buf, size);
        case MIRRORS:
            return mirror_format(buf, size);
        case CMDLINE:
            return ksnprintf(buf, size, "%s\n", kernel_cmdline());
        case PID_STATUS: {
            struct process_info p;
            if (!find(n->pid, &p))
                return 0; // gone since it was looked up
            const char *base = strrchr(p.name, '/'); // Linux shows the program's file name, not its path
            // Path (not Linux's): the program's path, its first 63 characters (M54c: is a bundle's app open)
            return ksnprintf(buf, size, "Name:\t%s\nState:\t%s\nTgid:\t%ld\nPid:\t%ld\nPPid:\t%ld\nPgid:\t%ld\nSid:\t%ld\nUid:\t%u\nThreads:\t%u\nPath:\t%s\nLogin:\t%u\nConfined:\t%u\nVmRSS:\t%lu kB\nCpuTime:\t%lu ms\n",
                             base != NULL ? base + 1 : p.name, p.state == 'Z' ? "Z (zombie)" : p.state == 'T' ? "T (stopped)" : "R (running)", p.pid, p.pid, p.ppid, p.pgid, p.sid,
                             p.uid, p.nthreads, p.name, p.login, p.confined, p.resident * (PAGE_SIZE / 1024), p.cpu_ns / 1000000);
        }
        case PID_STAT: { // Linux's, up to rss: libdispatch counts its workers that run with it
            struct process_info p;
            bool asleep = false;
            process_thread_owner(n->tid, &asleep);
            if (!find(n->pid, &p))
                return 0;
            const char *base = strrchr(p.name, '/');
            // shortcut: page faults, times of children, the start time and the memory's size are 0; count them when a program asks
            return ksnprintf(buf, size, "%ld (%s) %c %ld %ld %ld 0 -1 0 0 0 0 0 %lu 0 0 0 20 0 %u 0 0 0 %lu\n", n->tid,
                             base != NULL ? base + 1 : p.name, p.state == 'R' && asleep ? 'S' : p.state, p.ppid, p.pgid, p.sid,
                             p.cpu_ns / 10000000, p.nthreads, p.resident);
        }
        default:
            return 0;
    }
}

// /proc/PID/mem: the offset is the address
static int64_t mem_io(int64_t pid, uint64_t addr, void *buf, uint64_t len, bool write)
{
    uint8_t *page = kmalloc(PAGE_SIZE); // buf is in the caller's address space, which isn't there during the copy
    uint64_t done = 0;
    int64_t r = 0;
    while (done < len)
    {
        uint64_t n = len - done < PAGE_SIZE ? len - done : PAGE_SIZE;
        if (write)
            memcpy(page, (const uint8_t *)buf + done, n);
        r = process_memory(pid, addr + done, page, n, write);
        if (r <= 0)
            break;
        if (!write)
            memcpy((uint8_t *)buf + done, page, (size_t)r);
        done += (uint64_t)r;
    }
    kfree(page);
    return done > 0 ? (int64_t)done : r;
}

static int64_t maps_read(int64_t pid, uint64_t offset, void *buf, uint64_t len)
{
    int64_t size = process_format_maps(pid, NULL, 0);
    if (size < 0)
        return size == -ESRCH ? 0 : size; // gone: empty
    char *text = kmalloc((size_t)size + 1);
    int64_t n = process_format_maps(pid, text, (size_t)size + 1);
    if (n > size)
        n = size; // it mapped more in between
    int64_t got = n < 0 || offset >= (uint64_t)n ? 0 : (uint64_t)n - offset < len ? n - (int64_t)offset : (int64_t)len;
    if (got > 0)
        memcpy(buf, text + offset, (size_t)got);
    kfree(text);
    return got;
}

static int64_t proc_readlink(struct vnode *v, char *buf, uint64_t size)
{
    struct proc_node *n = node_of(v);
    return n->kind == PID_EXE ? process_exe(n->pid, buf, size) : n->kind == PID_CWD ? process_cwd(n->pid, buf, size) : -EINVAL;
}

static int64_t auxv_read(int64_t pid, uint64_t offset, void *buf, uint64_t len)
{
    uint8_t aux[512];
    int64_t n = process_auxv(pid, aux, sizeof(aux));
    if (n < 0 || offset >= (uint64_t)n)
        return n == -ESRCH || n >= 0 ? 0 : n;
    uint64_t got = (uint64_t)n - offset < len ? (uint64_t)n - offset : len;
    memcpy(buf, aux + offset, got);
    return (int64_t)got;
}

static int64_t proc_read(struct vnode *v, uint64_t offset, void *buf, uint64_t len)
{
    if (node_of(v)->kind == PID_MEM)
        return mem_io(node_of(v)->pid, offset, buf, len, false);
    if (node_of(v)->kind == PID_AUXV)
        return auxv_read(node_of(v)->pid, offset, buf, len);
    if (node_of(v)->kind == PID_MAPS)
        return maps_read(node_of(v)->pid, offset, buf, len);
    char *text = kmalloc(TEXT_MAX);
    size_t n = render(node_of(v), text, TEXT_MAX);
    if (n >= TEXT_MAX)
        n = TEXT_MAX - 1; // shortcut: text past 16 KiB is cut off; only a very long mount list gets there
    uint64_t got = offset >= n ? 0 : n - offset < len ? n - offset : len;
    if (got > 0)
        memcpy(buf, text + offset, got); // buf may be the user's: the syscall checked it
    kfree(text);
    return (int64_t)got;
}

// only /proc/net/config, /proc/net/firewall, /proc/profile (root only: the vfs checks the 0 mode bits) and /proc/PID/mem take writes
static int64_t proc_write(struct vnode *v, uint64_t offset, const void *buf, uint64_t len)
{
    if (node_of(v)->kind == PID_MEM)
        return mem_io(node_of(v)->pid, offset, (void *)buf, len, true);
    if (thread_current_process()->own_root) // the machine's settings are not a container's (M60a)
        return -EPERM;
    if (node_of(v)->kind == PROFILE) // any write starts the profile over
    {
        profile_reset();
        return (int64_t)len;
    }
    if (node_of(v)->kind != NETCONFIG && node_of(v)->kind != FIREWALL)
        return -EROFS;
    char line[512];
    if (len == 0 || len >= sizeof(line))
        return -EINVAL;
    memcpy(line, buf, len); // buf may be the user's: the syscall checked it
    line[len] = '\0';
    int r = node_of(v)->kind == FIREWALL ? firewall_write(line) : net_configure(line);
    return r < 0 ? r : (int64_t)len;
}

static const struct vnode_ops dir_ops = { .lookup = proc_lookup, .readdir = proc_readdir, .put = proc_put };
// `echo rule > /proc/net/firewall` opens with O_TRUNC: nothing to cut off
static int proc_truncate(struct vnode *v, uint64_t size)
{
    (void)v;
    return size == 0 ? 0 : -EINVAL;
}

static const struct vnode_ops file_ops = { .read = proc_read, .write = proc_write, .truncate = proc_truncate, .readlink = proc_readlink, .put = proc_put };

struct vnode *procfs_init(void)
{
    devno = vfs_new_dev();
    node_init(&root, ROOT, 0, 1);
    node_init(&net, NET, 0, 2);
    node_init(&meminfo, MEMINFO, 0, 3);
    node_init(&mounts, MOUNTS, 0, 4);
    node_init(&resolv, RESOLV, 0, 5);
    node_init(&cmdline, CMDLINE, 0, 6);
    node_init(&netstatus, NETSTATUS, 0, 7);
    node_init(&netconfig, NETCONFIG, 0, 8);
    node_init(&profile, PROFILE, 0, 9);
    node_init(&mirrors, MIRRORS, 0, 10);
    node_init(&stat, STAT, 0, 11);
    node_init(&firewall, FIREWALL, 0, 10);
    node_init(&sockets, SOCKETS, 0, 11);
    return &root.vn;
}
