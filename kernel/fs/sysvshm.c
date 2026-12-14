// System V shared memory (M45b): shmget, shmat, shmdt, shmctl, which PostgreSQL and older X11
// programs use. A segment is a SYS_SHM object (fs/shm.c) under a key; shmat maps its pages shared,
// and the mapping holds its own page references, so IPC_RMID can drop the segment at once: the
// memory stays until the last attachment goes, as on Linux.
#include <stdint.h>
#include <stdbool.h>
#include "fs/sysvshm.h"
#include "fs/shm.h"
#include "core/process.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "fs/vfs.h"
#include "mm/uspace.h"
#include "mm/pmm.h"
#include "lib/string.h"

#define SEGS_MAX 128

struct seg {
    int32_t id;          // 0: a free slot
    int32_t key;         // 0 (IPC_PRIVATE): none
    struct file *shm;
    uint64_t size;
    uint32_t uid, gid, cuid, cgid, mode;
    int64_t cpid, lpid;
    int64_t ctime;
};

// shortcut: a fixed table and one lock, searched in full; SEGS_MAX segments in the whole system
static spinlock_t lock = SPINLOCK_INIT;
static struct seg segs[SEGS_MAX];
static int32_t next_seq = 1;

// may the caller read (or write) segment s? lock held
static bool seg_permitted(const struct seg *s, bool write)
{
    const struct cred *c = current_cred();
    if (c->euid == 0)
        return true;
    uint32_t bits = c->euid == s->uid || c->euid == s->cuid ? s->mode >> 6
                  : c->egid == s->gid || cred_in_group(c, s->gid) ? s->mode >> 3 : s->mode;
    return (bits & (write ? 2 : 4)) != 0;
}

static struct seg *by_id(int64_t id)
{
    for (int i = 0; i < SEGS_MAX; i++)
        if (segs[i].id != 0 && segs[i].id == id)
            return &segs[i];
    return NULL;
}

int64_t sysvshm_get(int64_t key, uint64_t size, uint64_t flags)
{
    int64_t err;
    // made outside the lock (it allocates the pages); dropped if a segment with the key exists
    struct file *fresh = NULL;
    if (key == IPC_PRIVATE || (flags & IPC_CREAT))
    {
        fresh = shm_create(size, &err);
        if (fresh == NULL)
            return err;
    }

    uint64_t irq = spin_lock_irqsave(&lock);
    struct seg *s = NULL;
    if (key != IPC_PRIVATE)
        for (int i = 0; i < SEGS_MAX && s == NULL; i++)
            if (segs[i].id != 0 && segs[i].key == (int32_t)key)
                s = &segs[i];
    if (s != NULL)
    {
        err = (flags & IPC_CREAT) && (flags & IPC_EXCL) ? -EEXIST
            : size > s->size ? -EINVAL
            : !seg_permitted(s, false) ? -EACCES : s->id;
    }
    else if (fresh == NULL)
        err = -ENOENT;
    else
    {
        for (int i = 0; i < SEGS_MAX && s == NULL; i++)
            if (segs[i].id == 0)
                s = &segs[i];
        if (s == NULL)
            err = -ENOSPC;
        else
        {
            const struct cred *c = current_cred();
            // ids: slot index in the low bits, a sequence above, so a stale id doesn't name a new segment
            *s = (struct seg){ .id = (int32_t)((next_seq++ & 0xFFFF) << 8 | (s - segs)) + 1, .key = (int32_t)key,
                               .shm = fresh, .size = size, .uid = c->euid, .gid = c->egid, .cuid = c->euid,
                               .cgid = c->egid, .mode = flags & 0777, .cpid = thread_current_process()->pid };
            fresh = NULL;
            err = s->id;
        }
    }
    spin_unlock_irqrestore(&lock, irq);
    if (fresh != NULL)
        file_unref(fresh);
    return err;
}

int64_t sysvshm_at(int64_t id, uint64_t addr, uint64_t flags)
{
    uint64_t irq = spin_lock_irqsave(&lock);
    struct seg *s = by_id(id);
    bool ro = flags & SHM_RDONLY;
    int64_t err = s == NULL ? -EINVAL : !seg_permitted(s, !ro) ? -EACCES : 0;
    struct file *shm = NULL;
    uint64_t size = 0;
    if (err == 0)
    {
        shm = s->shm;
        file_ref(shm); // kept while mapping, even if IPC_RMID comes meanwhile
        size = s->size;
        s->lpid = thread_current_process()->pid;
    }
    spin_unlock_irqrestore(&lock, irq);
    if (err < 0)
        return err;

    if (addr != 0 && (flags & SHM_RND))
        addr = ALIGN_DOWN(addr, PAGE_SIZE);
    uint64_t npages;
    const uint64_t *pages = shm_pages(shm, &npages);
    uint64_t prot = PROT_READ | (ro ? 0 : PROT_WRITE);
    int64_t r = uspace_mmap(&thread_current_process()->mem, addr, size, prot, MAP_SHARED | (addr != 0 ? MAP_FIXED : 0),
                            NULL, 0, false, pages);
    file_unref(shm);
    return r;
}

int64_t sysvshm_dt(uint64_t addr)
{
    return uspace_unmap_area(&thread_current_process()->mem, addr);
}

int64_t sysvshm_ctl(int64_t id, int64_t cmd, struct sys_shmid_ds *ds)
{
    struct file *dead = NULL;
    uint64_t irq = spin_lock_irqsave(&lock);
    struct seg *s = by_id(id);
    const struct cred *c = current_cred();
    int64_t err = 0;
    if (s == NULL)
        err = -EINVAL;
    else if (cmd == IPC_STAT)
    {
        if (!seg_permitted(s, false))
            err = -EACCES;
        else
            *ds = (struct sys_shmid_ds){ .key = s->key, .uid = s->uid, .gid = s->gid, .cuid = s->cuid, .cgid = s->cgid,
                                         .mode = (uint16_t)s->mode, .segsz = s->size, .ctime = s->ctime,
                                         .cpid = (int32_t)s->cpid, .lpid = (int32_t)s->lpid };
    }
    else if (cmd == IPC_SET || cmd == IPC_RMID)
    {
        if (c->euid != 0 && c->euid != s->uid && c->euid != s->cuid)
            err = -EPERM;
        else if (cmd == IPC_SET)
        {
            s->uid = ds->uid;
            s->gid = ds->gid;
            s->mode = ds->mode & 0777;
        }
        else
        {
            dead = s->shm;
            *s = (struct seg){ 0 };
        }
    }
    else
        err = -EINVAL;
    spin_unlock_irqrestore(&lock, irq);
    if (dead != NULL)
        file_unref(dead);
    return err;
}
