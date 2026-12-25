#include "core/group.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/syscall_impl.h"
#include "drivers/timer.h"
#include "fs/file.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "net/container.h"

#define WEIGHT 100              // a group's share of a busy cpu unless it says otherwise, and the system's own
#define BURST_NS 50000000ULL    // what a limited group may use at once after a pause

// All counters are changed with __atomic: they are charged from the scheduler and page faults
struct group {
    uint32_t refs;
    struct group *parent;       // a reference
    struct sys_group max;       // only the limits in it; one word each, so a reader needs no lock
    uint64_t pages, tasks, cpu_ns, disk, killed;
    uint64_t cpu_at, disk_at;   // when what it used so far is paid for at its limit's rate
    uint64_t vtime;             // cpu time over weight
    uint32_t addr;
};

static uint64_t system_vtime, floor_vtime; // the system's own processes', and the largest any group was charged up to
static uint32_t count;

#define GET(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)

bool groups_exist(void)
{
    return GET(count) != 0;
}

struct group *group_ref(struct group *g)
{
    if (g != NULL)
        __atomic_fetch_add(&g->refs, 1, __ATOMIC_RELAXED);
    return g;
}

void group_put(struct group *g)
{
    while (g != NULL && __atomic_sub_fetch(&g->refs, 1, __ATOMIC_ACQ_REL) == 0)
    {
        struct group *up = g->parent;
        if (g->addr != 0)
            container_net_drop(g->addr);
        kfree(g);
        __atomic_fetch_sub(&count, 1, __ATOMIC_RELAXED);
        g = up;
    }
}

bool group_within(const struct group *g, const struct group *top)
{
    while (g != NULL && g != top)
        g = g->parent;
    return g == top;
}

struct group *group_memory_full(struct group *g, uint64_t n)
{
    for (; g != NULL; g = g->parent)
        if (GET(g->max.memory_max) != 0 && GET(g->pages) + n > GET(g->max.memory_max) / PAGE_SIZE)
            return g;
    return NULL;
}

void group_memory(struct group *g, int64_t n)
{
    for (; g != NULL; g = g->parent)
        __atomic_fetch_add(&g->pages, (uint64_t)n, __ATOMIC_RELAXED);
}

void group_killed(struct group *g)
{
    for (; g != NULL; g = g->parent)
        __atomic_fetch_add(&g->killed, 1, __ATOMIC_RELAXED);
}

bool group_task_new(struct group *g)
{
    for (struct group *i = g; i != NULL; i = i->parent)
    {
        uint64_t max = GET(i->max.tasks_max);
        if (__atomic_fetch_add(&i->tasks, 1, __ATOMIC_RELAXED) < max || max == 0)
            continue;
        for (struct group *j = g; ; j = j->parent) // back out of those counted, this one too
        {
            __atomic_fetch_sub(&j->tasks, 1, __ATOMIC_RELAXED);
            if (j == i)
                return false;
        }
    }
    return true;
}

void group_task_end(struct group *g)
{
    for (; g != NULL; g = g->parent)
        __atomic_fetch_sub(&g->tasks, 1, __ATOMIC_RELAXED);
}

// *at moves on by ns from where it was, but from no earlier than from
static void advance(uint64_t *at, uint64_t from, uint64_t ns)
{
    uint64_t old = GET(*at), new;
    do
        new = (old < from ? from : old) + ns;
    while (!__atomic_compare_exchange_n(at, &old, new, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

void group_cpu(struct group *g, uint64_t ns)
{
    if (!groups_exist())
        return;
    // a group that slept doesn't get all it missed at once
    uint64_t now = timer_ns(), floor = GET(floor_vtime), weight = g == NULL || GET(g->max.weight) == 0 ? WEIGHT : GET(g->max.weight);
    uint64_t *v = g == NULL ? &system_vtime : &g->vtime;
    advance(v, floor > BURST_NS ? floor - BURST_NS : 0, ns * WEIGHT / weight);
    if (GET(*v) > floor)
        __atomic_store_n(&floor_vtime, GET(*v), __ATOMIC_RELAXED);
    for (; g != NULL; g = g->parent)
    {
        __atomic_fetch_add(&g->cpu_ns, ns, __ATOMIC_RELAXED);
        uint64_t max = GET(g->max.cpu_max);
        if (max != 0)
            advance(&g->cpu_at, now - BURST_NS, ns * 1000 / max);
    }
}

void group_disk(struct group *g, uint64_t bytes)
{
    for (; g != NULL; g = g->parent)
    {
        __atomic_fetch_add(&g->disk, bytes, __ATOMIC_RELAXED);
        uint64_t max = GET(g->max.disk_max);
        if (max != 0)
            advance(&g->disk_at, timer_ns() - BURST_NS, bytes * 1000000 / max * 1000);
    }
}

uint64_t group_debt(struct group *g, uint64_t now)
{
    uint64_t until = now;
    for (; g != NULL; g = g->parent)
    {
        if (GET(g->max.cpu_max) != 0 && GET(g->cpu_at) > until)
            until = GET(g->cpu_at);
        if (GET(g->max.disk_max) != 0 && GET(g->disk_at) > until)
            until = GET(g->disk_at);
    }
    return until - now;
}

uint64_t group_vtime(const struct group *g)
{
    return g == NULL ? GET(system_vtime) : GET(g->vtime);
}

uint32_t group_address(struct group *g)
{
    while (g != NULL && g->addr == 0)
        g = g->parent;
    return g != NULL ? g->addr : 0;
}

// ---- SYS_GROUP ----

static void group_close(struct file *f)
{
    group_put(f->priv);
}

static const struct file_ops group_ops = { .close = group_close };

static int64_t install(struct group *g) // takes over the reference
{
    struct file *f = file_alloc(&group_ops, SYS_STAT_CHR);
    f->priv = g;
    return fd_install(f, true);
}

static bool limits_ok(const struct sys_group *l)
{
    return l->weight <= 10000 && l->cpu_max <= 1000 * 1000 && (l->memory_max == 0 || l->memory_max >= PAGE_SIZE)
        && (l->disk_max == 0 || l->disk_max >= 1000);
}

static void set_limits(struct group *g, const struct sys_group *l)
{
    __atomic_store_n(&g->max.memory_max, l->memory_max, __ATOMIC_RELAXED);
    __atomic_store_n(&g->max.tasks_max, l->tasks_max, __ATOMIC_RELAXED);
    __atomic_store_n(&g->max.cpu_max, l->cpu_max, __ATOMIC_RELAXED);
    __atomic_store_n(&g->max.weight, l->weight, __ATOMIC_RELAXED);
    __atomic_store_n(&g->max.disk_max, l->disk_max, __ATOMIC_RELAXED);
}

int64_t sys_group(uint64_t op, uint64_t a, uint64_t user, uint64_t sig)
{
    struct process *p = thread_current_process();
    if (current_cred()->euid != 0 || p->own_root) // a container can't make itself more room
        return -EPERM;
    struct sys_group l;
    int64_t err = op == SYS_GROUP_NEW || op == SYS_GROUP_SET ? copy_from_user(&l, user, sizeof(l)) : 0;
    if (err < 0)
        return err;
    if ((op == SYS_GROUP_NEW || op == SYS_GROUP_SET) && !limits_ok(&l))
        return -EINVAL;
    if (op == SYS_GROUP_NEW)
    {
        struct group *g = kmalloc(sizeof(*g));
        *g = (struct group){ .refs = 1, .parent = group_ref(p->group), .vtime = GET(floor_vtime) };
        if (l.address != 0 && (g->addr = container_net_new()) == 0)
        {
            group_put(g->parent);
            kfree(g);
            return -ENOSPC;
        }
        set_limits(g, &l);
        __atomic_fetch_add(&count, 1, __ATOMIC_RELAXED);
        return install(g);
    }
    if (op == SYS_GROUP_OPEN)
    {
        struct group *g = process_group_of((int64_t)a);
        return g != NULL ? install(g) : -ESRCH;
    }

    AUTO_FILE struct file *f = fd_get((int64_t)a);
    if (f == NULL || f->ops != &group_ops)
        return f == NULL ? -EBADF : -EINVAL;
    struct group *g = f->priv;
    switch (op)
    {
        case SYS_GROUP_SET:
            set_limits(g, &l);
            return 0;
        case SYS_GROUP_GET:
            l = g->max;
            l.address = g->addr;
            l.memory = GET(g->pages) * PAGE_SIZE;
            l.tasks = GET(g->tasks);
            l.cpu_ns = GET(g->cpu_ns);
            l.disk = GET(g->disk);
            l.killed = GET(g->killed);
            return copy_to_user(user, &l, sizeof(l));
        case SYS_GROUP_JOIN:
            return process_group_join(g);
        case SYS_GROUP_KILL:
            if (sig >= NSIG)
                return -EINVAL;
            process_group_kill(g, (int)sig);
            return 0;
        default:
            return -EINVAL;
    }
}
