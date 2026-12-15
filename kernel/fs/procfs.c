// /proc (M26f). The fixed entries are static vnodes; a process's directory and its status file
// are made at lookup and freed at their last put. Every read makes the whole text afresh (it is
// short) and returns the part at the offset.
#include <stdint.h>
#include <stdbool.h>
#include "fs/procfs.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/profile.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "net/net.h"

#define TEXT_MAX 4096

enum kind { ROOT, NET, MEMINFO, MOUNTS, RESOLV, CMDLINE, NETSTATUS, NETCONFIG, PROFILE, PID_DIR, PID_STATUS };

struct proc_node {
    struct vnode vn;
    enum kind kind;
    int64_t pid; // PID_DIR, PID_STATUS
};

static const struct vnode_ops dir_ops, file_ops;
static uint32_t devno;
static struct proc_node root, net, meminfo, mounts, resolv, cmdline, netstatus, netconfig, profile;

static struct proc_node *node_of(struct vnode *v)
{
    return (struct proc_node *)v;
}

static void node_init(struct proc_node *n, enum kind kind, int64_t pid, uint64_t ino)
{
    bool dir = kind == ROOT || kind == NET || kind == PID_DIR;
    *n = (struct proc_node){ .kind = kind, .pid = pid };
    n->vn = (struct vnode){ .type = dir ? VFS_DIR : VFS_FILE, .mode = dir ? 0555 : 0444, .dev = devno,
                            .ino = ino, .nlink = dir ? 2 : 1, .refs = 1, .ops = dir ? &dir_ops : &file_ops };
}

static struct vnode *pid_node(enum kind kind, int64_t pid)
{
    struct proc_node *n = kmalloc(sizeof(*n));
    node_init(n, kind, pid, 1000 + (uint64_t)pid * 2 + (kind == PID_STATUS));
    return &n->vn;
}

static void proc_put(struct vnode *v)
{
    struct proc_node *n = node_of(v);
    if ((n->kind == PID_DIR || n->kind == PID_STATUS) && __atomic_sub_fetch(&v->refs, 1, __ATOMIC_ACQ_REL) == 0)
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

static struct vnode *proc_lookup(struct vnode *dir, const char *name, size_t len)
{
    struct proc_node *d = node_of(dir);
    if (d->kind == NET)
        return name_is(name, len, "resolv.conf") ? &resolv.vn : name_is(name, len, "status") ? &netstatus.vn : name_is(name, len, "config") ? &netconfig.vn : NULL;
    if (d->kind == PID_DIR)
        return name_is(name, len, "status") ? pid_node(PID_STATUS, d->pid) : NULL;
    if (name_is(name, len, "meminfo"))
        return &meminfo.vn;
    if (name_is(name, len, "mounts"))
        return &mounts.vn;
    if (name_is(name, len, "profile"))
        return &profile.vn;
    if (name_is(name, len, "cmdline"))
        return &cmdline.vn;
    if (name_is(name, len, "net"))
        return &net.vn;
    if (name_is(name, len, "self")) // the caller's own directory (not listed, as on Linux it is a link)
        return pid_node(PID_DIR, thread_current_process()->pid);

    int64_t pid = 0;
    for (size_t i = 0; i < len; i++)
    {
        if (name[i] < '0' || name[i] > '9' || pid > INT64_MAX / 10 - 9)
            return NULL;
        pid = pid * 10 + (name[i] - '0');
    }
    struct process_info info;
    return len > 0 && find(pid, &info) ? pid_node(PID_DIR, pid) : NULL;
}

static int proc_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    struct proc_node *d = node_of(dir);
    static const char *const fixed[] = { "meminfo", "mounts", "net", "cmdline", "profile" };
    const char *name = NULL;
    uint32_t type = VFS_FILE;
    if (d->kind == NET)
        name = index == 0 ? "resolv.conf" : index == 1 ? "status" : index == 2 ? "config" : NULL;
    else if (d->kind == PID_DIR)
        name = index == 0 ? "status" : NULL;
    else if (index < 5)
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
        if (index - 5 < (uint64_t)n)
            ksnprintf(out->name, sizeof(out->name), "%ld", all[index - 5].pid);
        kfree(all);
        if (index - 5 >= (uint64_t)n)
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
            return ksnprintf(buf, size, "MemTotal: %lu kB\nMemFree: %lu kB\n", pmm_usable_pages() * (PAGE_SIZE / 1024),
                             pmm_free_pages() * (PAGE_SIZE / 1024));
        case MOUNTS:
            return vfs_format_mounts(buf, size);
        case NETSTATUS:
            return net_format_status(buf, size);
        case RESOLV:
            return net_format_resolv(buf, size);
        case PROFILE:
            return profile_format(buf, size);
        case CMDLINE:
            return ksnprintf(buf, size, "%s\n", kernel_cmdline());
        case PID_STATUS: {
            struct process_info p;
            if (!find(n->pid, &p))
                return 0; // gone since it was looked up
            const char *base = strrchr(p.name, '/'); // Linux shows the program's file name, not its path
            // Path (not Linux's): the program's path, its first 63 characters (M54c: is a bundle's app open)
            return ksnprintf(buf, size, "Name:\t%s\nState:\t%s\nPid:\t%ld\nPPid:\t%ld\nPgid:\t%ld\nSid:\t%ld\nUid:\t%u\nThreads:\t%u\nPath:\t%s\nLogin:\t%u\n",
                             base != NULL ? base + 1 : p.name, p.state == 'Z' ? "Z (zombie)" : p.state == 'T' ? "T (stopped)" : "R (running)", p.pid, p.ppid, p.pgid, p.sid,
                             p.uid, p.nthreads, p.name, p.login);
        }
        default:
            return 0;
    }
}

static int64_t proc_read(struct vnode *v, uint64_t offset, void *buf, uint64_t len)
{
    char *text = kmalloc(TEXT_MAX);
    size_t n = render(node_of(v), text, TEXT_MAX);
    if (n >= TEXT_MAX)
        n = TEXT_MAX - 1; // shortcut: text past 4 KiB is cut off; only a very long mount list gets there
    uint64_t got = offset >= n ? 0 : n - offset < len ? n - offset : len;
    if (got > 0)
        memcpy(buf, text + offset, got); // buf may be the user's: the syscall checked it
    kfree(text);
    return (int64_t)got;
}

// only /proc/net/config and /proc/profile take writes (root only: the vfs checks the 0 mode bits)
static int64_t proc_write(struct vnode *v, uint64_t offset, const void *buf, uint64_t len)
{
    (void)offset;
    if (node_of(v)->kind == PROFILE) // any write starts the profile over
    {
        profile_reset();
        return (int64_t)len;
    }
    if (node_of(v)->kind != NETCONFIG)
        return -EROFS;
    char line[128];
    if (len == 0 || len >= sizeof(line))
        return -EINVAL;
    memcpy(line, buf, len); // buf may be the user's: the syscall checked it
    line[len] = '\0';
    int r = net_configure(line);
    return r < 0 ? r : (int64_t)len;
}

static const struct vnode_ops dir_ops = { .lookup = proc_lookup, .readdir = proc_readdir, .put = proc_put };
static const struct vnode_ops file_ops = { .read = proc_read, .write = proc_write, .put = proc_put };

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
    return &root.vn;
}
