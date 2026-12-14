// POSIX record locks (fcntl F_GETLK, F_SETLK, F_SETLKW), M45a. A lock belongs to a process and a
// file (dev, ino), not to a descriptor: closing any descriptor of the file drops all the process's
// locks on it, and exit drops them all, as POSIX says.
#include <stdint.h>
#include <stdbool.h>
#include "fs/rlock.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "mm/heap.h"

struct rlock {
    struct rlock *next;
    uint32_t dev;
    uint64_t ino;
    int64_t pid;
    int type;            // F_RDLCK or F_WRLCK
    uint64_t start, end; // bytes [start, end); end UINT64_MAX: to the end of the file, however long
};

// shortcut: one list and one lock for every file's locks, searched in full; a table per file if
// programs that lock a lot (databases) show it
static spinlock_t lock = SPINLOCK_INIT;
static struct rlock *locks;
static struct waitq waiters = WAITQ_INIT; // F_SETLKW sleepers, woken by every unlock

static bool same_file(const struct rlock *l, uint32_t dev, uint64_t ino)
{
    return l->dev == dev && l->ino == ino;
}

// another process's lock that keeps pid from taking type on [start, end), or NULL. lock held
static struct rlock *conflict(uint32_t dev, uint64_t ino, int64_t pid, int type, uint64_t start, uint64_t end)
{
    for (struct rlock *l = locks; l != NULL; l = l->next)
        if (same_file(l, dev, ino) && l->pid != pid && l->start < end && start < l->end
            && (type == F_WRLCK || l->type == F_WRLCK))
            return l;
    return NULL;
}

// takes [start, end) out of pid's locks on the file, splitting one that covers it; *spare is a
// node for the split (set to NULL if used). lock held
static void cut(uint32_t dev, uint64_t ino, int64_t pid, uint64_t start, uint64_t end, struct rlock **spare)
{
    for (struct rlock **link = &locks; *link != NULL; )
    {
        struct rlock *l = *link;
        if (!same_file(l, dev, ino) || l->pid != pid || l->end <= start || end <= l->start)
        {
            link = &l->next;
            continue;
        }
        if (l->start < start && end < l->end) // the middle goes: the tail becomes a lock of its own
        {
            struct rlock *tail = *spare;
            *spare = NULL;
            *tail = *l;
            tail->start = end;
            l->end = start;
            tail->next = l->next;
            l->next = tail;
            return;
        }
        if (l->start < start)
            l->end = start;
        else if (end < l->end)
            l->start = end;
        else
        {
            *link = l->next;
            kfree(l);
            continue;
        }
        link = &l->next;
    }
}

int64_t rlock_get(uint32_t dev, uint64_t ino, int64_t pid, int *type, uint64_t *start, uint64_t *end, int64_t *owner)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    struct rlock *c = conflict(dev, ino, pid, *type, *start, *end);
    if (c == NULL)
        *type = F_UNLCK;
    else
    {
        *type = c->type;
        *start = c->start;
        *end = c->end;
        *owner = c->pid;
    }
    spin_unlock_irqrestore(&lock, flags);
    return 0;
}

int64_t rlock_set(uint32_t dev, uint64_t ino, int64_t pid, int type, uint64_t start, uint64_t end, bool wait)
{
    struct rlock *node = kmalloc(sizeof(*node)), *spare = kmalloc(sizeof(*spare));
    if (node == NULL || spare == NULL)
    {
        kfree(node);
        kfree(spare);
        return -ENOMEM;
    }
    *node = (struct rlock){ .dev = dev, .ino = ino, .pid = pid, .type = type, .start = start, .end = end };

    int64_t err = 0;
    uint64_t flags = spin_lock_irqsave(&lock);
    while (type != F_UNLCK && conflict(dev, ino, pid, type, start, end) != NULL)
    {
        // shortcut: no deadlock detection (EDEADLK); two processes waiting for each other wait until a signal
        if (!wait)
            err = -EAGAIN;
        else if (signal_pending())
            err = -EINTR;
        if (err != 0)
            break;
        wait_on(&waiters, &lock);
    }
    if (err == 0)
    {
        cut(dev, ino, pid, start, end, &spare);
        if (type != F_UNLCK)
        {
            node->next = locks;
            locks = node;
            node = NULL;
        }
        wake_all(&waiters); // a lock changed: an unlock, or a write lock turned into a read lock
    }
    spin_unlock_irqrestore(&lock, flags);
    kfree(node);
    kfree(spare);
    return err;
}

void rlock_release(uint32_t dev, uint64_t ino, int64_t pid, bool all)
{
    bool any = false;
    uint64_t flags = spin_lock_irqsave(&lock);
    for (struct rlock **link = &locks; *link != NULL; )
    {
        struct rlock *l = *link;
        if (l->pid == pid && (all || same_file(l, dev, ino)))
        {
            *link = l->next;
            kfree(l);
            any = true;
        }
        else
            link = &l->next;
    }
    if (any)
        wake_all(&waiters);
    spin_unlock_irqrestore(&lock, flags);
}
