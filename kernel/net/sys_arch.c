// lwIP's operating system layer (lwip/sys.h) on kernel primitives: threads, semaphores and
// mailboxes on wait queues, mutexes on struct mutex, and SYS_ARCH_PROTECT as a spinlock.
#include <stdint.h>
#include <stdbool.h>
#include "lwip/sys.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "mm/heap.h"

void sys_init(void)
{
}

u32_t sys_now(void)
{
    return (u32_t)(timer_ns() / 1000000);
}

sys_thread_t sys_thread_new(const char *name, lwip_thread_fn fn, void *arg, int stacksize, int prio)
{
    (void)stacksize, (void)prio; // every kernel thread gets the same stack and priority
    return thread_create(name, fn, arg, 0);
}

void *lwip_port_calloc(size_t count, size_t size)
{
    if (size != 0 && count > SIZE_MAX / size)
        return NULL;
    void *p = kmalloc(count * size);
    memset(p, 0, count * size);
    return p;
}

// DHCP ids, ports and TCP sequence numbers: RDRAND/RDSEED (percpu.c; the timestamp counter without them)
uint32_t lwip_port_rand(void)
{
    return (uint32_t)random_u64();
}

// ---- SYS_ARCH_PROTECT: one lock for lwIP's short critical sections; it may nest ----

static spinlock_t prot_lock = SPINLOCK_INIT;
static volatile uint32_t prot_owner = UINT32_MAX; // the cpu holding prot_lock
static uint32_t prot_depth;

sys_prot_t sys_arch_protect(void)
{
    sys_prot_t flags = irq_save(); // so the owner stays on its cpu
    uint32_t me = this_cpu()->id;
    if (prot_owner != me)
    {
        spin_lock(&prot_lock);
        prot_owner = me;
    }
    prot_depth++;
    return flags;
}

void sys_arch_unprotect(sys_prot_t flags)
{
    if (--prot_depth == 0)
    {
        prot_owner = UINT32_MAX;
        spin_unlock(&prot_lock);
    }
    irq_restore(flags);
}

// Sleeps on wq (lock held) until woken, or false once timeout_ms (0: none) has passed since start.
static bool wait_ms(struct waitq *wq, spinlock_t *lock, uint64_t start, u32_t timeout_ms)
{
    if (timeout_ms == 0)
    {
        wait_on(wq, lock);
        return true;
    }
    uint64_t deadline = start + timeout_ms * 1000000ULL;
    if (timer_ns() >= deadline)
        return false;
    wait_on_until(wq, lock, deadline);
    return true;
}

static u32_t ms_since(uint64_t start)
{
    return (u32_t)((timer_ns() - start) / 1000000);
}

// ---- semaphores ----

struct sys_sem {
    spinlock_t lock;
    uint32_t count;
    struct waitq wq;
};

err_t sys_sem_new(sys_sem_t *sem, u8_t count)
{
    struct sys_sem *s = kmalloc(sizeof(*s));
    *s = (struct sys_sem){ .lock = SPINLOCK_INIT, .count = count, .wq = WAITQ_INIT };
    *sem = s;
    return ERR_OK;
}

void sys_sem_free(sys_sem_t *sem) { kfree(*sem); }
int sys_sem_valid(sys_sem_t *sem) { return *sem != NULL; }
void sys_sem_set_invalid(sys_sem_t *sem) { *sem = NULL; }

void sys_sem_signal(sys_sem_t *sem)
{
    struct sys_sem *s = *sem;
    uint64_t flags = spin_lock_irqsave(&s->lock);
    s->count++;
    wake_all(&s->wq);
    spin_unlock_irqrestore(&s->lock, flags);
}

// Not ended by signals: lwIP may still use what the waiter waits for (API messages on its stack).
// The socket layer never sleeps here for long (it polls in slices, net/socket.c).
u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout)
{
    struct sys_sem *s = *sem;
    uint64_t start = timer_ns();
    uint64_t flags = spin_lock_irqsave(&s->lock);

    while (s->count == 0)
    {
        if (!wait_ms(&s->wq, &s->lock, start, timeout))
        {
            spin_unlock_irqrestore(&s->lock, flags);
            return SYS_ARCH_TIMEOUT;
        }
    }
    s->count--;
    spin_unlock_irqrestore(&s->lock, flags);
    return ms_since(start);
}

// ---- mutexes ----

err_t sys_mutex_new(sys_mutex_t *mutex)
{
    struct mutex *m = kmalloc(sizeof(*m));
    *m = (struct mutex)MUTEX_INIT;
    *mutex = m;
    return ERR_OK;
}

void sys_mutex_free(sys_mutex_t *mutex) { kfree(*mutex); }
int sys_mutex_valid(sys_mutex_t *mutex) { return *mutex != NULL; }
void sys_mutex_set_invalid(sys_mutex_t *mutex) { *mutex = NULL; }
void sys_mutex_lock(sys_mutex_t *mutex) { mutex_lock(*mutex); }
void sys_mutex_unlock(sys_mutex_t *mutex) { mutex_unlock(*mutex); }

// ---- mailboxes: a ring of pointers ----

struct sys_mbox {
    spinlock_t lock;
    struct waitq wq;        // posters waiting for room and fetchers waiting for a message
    uint32_t size, head, tail; // head - tail messages queued
    void *msgs[];
};

err_t sys_mbox_new(sys_mbox_t *mbox, int size)
{
    if (size <= 0)
        size = 1;
    struct sys_mbox *m = kmalloc(sizeof(*m) + size * sizeof(void *));
    *m = (struct sys_mbox){ .lock = SPINLOCK_INIT, .wq = WAITQ_INIT, .size = size };
    *mbox = m;
    return ERR_OK;
}

void sys_mbox_free(sys_mbox_t *mbox) { kfree(*mbox); }
int sys_mbox_valid(sys_mbox_t *mbox) { return *mbox != NULL; }
void sys_mbox_set_invalid(sys_mbox_t *mbox) { *mbox = NULL; }

// adds msg if there is room (lock held)
static bool mbox_put(struct sys_mbox *m, void *msg)
{
    if (m->head - m->tail == m->size)
        return false;
    m->msgs[m->head++ % m->size] = msg;
    wake_all(&m->wq);
    return true;
}

void sys_mbox_post(sys_mbox_t *mbox, void *msg)
{
    struct sys_mbox *m = *mbox;
    uint64_t flags = spin_lock_irqsave(&m->lock);
    while (!mbox_put(m, msg))
        wait_on(&m->wq, &m->lock);
    spin_unlock_irqrestore(&m->lock, flags);
}

err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg)
{
    struct sys_mbox *m = *mbox;
    uint64_t flags = spin_lock_irqsave(&m->lock);
    bool ok = mbox_put(m, msg);
    spin_unlock_irqrestore(&m->lock, flags);
    return ok ? ERR_OK : ERR_MEM;
}

err_t sys_mbox_trypost_fromisr(sys_mbox_t *mbox, void *msg)
{
    return sys_mbox_trypost(mbox, msg);
}

static void mbox_take(struct sys_mbox *m, void **msg)
{
    void *v = m->msgs[m->tail++ % m->size];
    if (msg != NULL)
        *msg = v;
    wake_all(&m->wq);
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout)
{
    struct sys_mbox *m = *mbox;
    uint64_t start = timer_ns();
    uint64_t flags = spin_lock_irqsave(&m->lock);

    while (m->head == m->tail)
    {
        if (!wait_ms(&m->wq, &m->lock, start, timeout))
        {
            spin_unlock_irqrestore(&m->lock, flags);
            return SYS_ARCH_TIMEOUT;
        }
    }
    mbox_take(m, msg);
    spin_unlock_irqrestore(&m->lock, flags);
    return ms_since(start);
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg)
{
    struct sys_mbox *m = *mbox;
    uint64_t flags = spin_lock_irqsave(&m->lock);
    bool empty = m->head == m->tail;
    if (!empty)
        mbox_take(m, msg);
    spin_unlock_irqrestore(&m->lock, flags);
    return empty ? SYS_MBOX_EMPTY : 0;
}

// The Internet checksum's sum, folded to 16 bits and not inverted, in memory's byte order: the sum of 64-bit words with the
// carries put back is the same modulo 65535 as that of 16-bit ones.
uint16_t lwip_port_chksum(const void *data, int len)
{
    const uint8_t *p = data;
    uint64_t sum = 0, w;
    for (; len >= 8; p += 8, len -= 8)
    {
        __builtin_memcpy(&w, p, 8); // inlined: with -ffreestanding a plain memcpy is a call
        sum += w;
        sum += sum < w;
    }
    if (len > 0)
    {
        w = 0;
        memcpy(&w, p, len);
        sum += w;
        sum += sum < w;
    }
    sum = (sum & 0xFFFFFFFF) + (sum >> 32);
    sum = (sum & 0xFFFFFFFF) + (sum >> 32);
    sum = (sum & 0xFFFF) + (sum >> 16);
    sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)((sum & 0xFFFF) + (sum >> 16));
}
