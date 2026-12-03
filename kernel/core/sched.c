#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/fpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/kprintf.h"
#include "mm/heap.h"
#include "mm/vmm.h"

#define STACK_SIZE 16384 // shortcut: no guard page, an overflow silently corrupts the heap; add one with per-thread mappings
#define MSR_FS_BASE 0xC0000100

struct thread {
    uint64_t rsp;           // saved stack pointer while the thread is not running
    struct thread *next;    // next thread in the run queue or the zombie list
    const char *name;
    bool dead;
    uint64_t cr3;           // physical address of this thread's PML4
    void *stack;            // NULL for the boot thread, which keeps Limine's stack
    struct process *process; // the user process this thread runs, or NULL for kernel threads
    bool blocked;           // asleep in a wait queue, not in the run queue
    bool wake_pending;      // thread_wake came while it wasn't asleep: don't fall asleep next time
    struct waitq *waitq;    // the queue it sleeps in
    struct thread *wait_next;
    uint64_t fs_base;       // user TLS pointer (FS base msr), switched with the thread
    uint64_t wake_at;       // in wait_on_until: the timer_ns() it is woken at
    struct thread *timed_next; // in the list of threads in wait_on_until
    int errno_value;        // thread_errno()
    struct fpu_state fpu;  // user x87/SSE registers while the thread is switched out
};

void switch_context(uint64_t *old_rsp, uint64_t new_rsp); // switch.S
void thread_trampoline(void);                             // switch.S

// shortcut: one run queue shared by all CPUs behind one lock; split it per CPU (with work stealing) when lock contention shows up.
// Lock order: sched_lock before heap_lock/pmm_lock, never the other way round. Every other
// lock (pipes, tty, processes) comes before sched_lock: wait_on and wake_all take it inside them.
// sched_lock also guards all wait queues and the blocked/wake_pending fields.
static spinlock_t sched_lock = SPINLOCK_INIT;
static struct thread *queue_head, *queue_tail;   // ready to run, first in first out
static struct thread *zombies;                   // exited, waiting to be freed
static struct thread *timed;                     // in wait_on_until, linked through timed_next
static uint64_t idle_cpus;                       // bit n: cpu n runs its idle thread

static struct thread boot_thread;   // kmain

static void enqueue(struct thread *t)
{
    t->next = NULL;
    if (queue_tail != NULL)
        queue_tail->next = t;
    else
        queue_head = t;
    queue_tail = t;
}

static struct thread *dequeue(void)
{
    struct thread *t = queue_head;
    if (t != NULL) {
        queue_head = t->next;
        if (queue_head == NULL)
            queue_tail = NULL;
    }
    return t;
}

static struct thread *thread_alloc(const char *name, void (*entry)(void *), void *arg, uint64_t cr3)
{
    struct thread *t = kmalloc(sizeof(*t));
    *t = (struct thread){ .name = name, .cr3 = cr3 != 0 ? cr3 : vmm_kernel_pml4(), .stack = kmalloc(STACK_SIZE) };
    t->fpu = fpu_default;

    // Build the stack switch_context expects: RFLAGS, 6 saved registers, then the return address.
    uint64_t *sp = (uint64_t *)((uint8_t *)t->stack + STACK_SIZE);
    *--sp = (uint64_t)thread_trampoline; // switch_context "returns" here
    *--sp = 0;                           // rbp
    *--sp = 0;                           // rbx
    *--sp = (uint64_t)entry;             // r12
    *--sp = (uint64_t)arg;               // r13
    *--sp = 0;                           // r14
    *--sp = 0;                           // r15
    *--sp = 0x2;                         // rflags: interrupts off (thread_trampoline turns them on), AC clear
    t->rsp = (uint64_t)sp;
    return t;
}

static void idle_loop(void *arg)
{
    (void)arg;
    for (;;)
        wait_for_interrupt();
}

void sched_init(void)
{
    struct cpu *cpu = this_cpu();
    boot_thread.name = "kmain";
    boot_thread.cr3 = vmm_kernel_pml4();
    boot_thread.fpu = fpu_default;
    cpu->current = &boot_thread;
    cpu->idle = thread_alloc("idle", idle_loop, NULL, 0);   // never in the queue
}

// On an AP: the code running now, on the stack Limine gave this CPU, becomes its idle thread.
void sched_init_ap(void)
{
    struct thread *t = kmalloc(sizeof(*t));
    *t = (struct thread){ .name = "idle", .cr3 = vmm_kernel_pml4() }; // stack NULL: never freed, never enters user mode
    t->fpu = fpu_default;

    struct cpu *cpu = this_cpu();
    cpu->current = t;
    cpu->idle = t;

    uint64_t flags = spin_lock_irqsave(&sched_lock);
    idle_cpus |= 1ULL << cpu->id;
    spin_unlock_irqrestore(&sched_lock, flags);
}

// Puts t in the run queue and wakes an idle cpu for it now instead of at its next tick.
// Called with sched_lock held.
static void make_runnable(struct thread *t)
{
    enqueue(t);
    uint64_t others = idle_cpus & ~(1ULL << this_cpu()->id);
    if (others != 0)
        smp_reschedule(__builtin_ctzll(others));
}

struct thread *thread_create(const char *name, void (*entry)(void *), void *arg, uint64_t cr3)
{
    struct thread *t = thread_alloc(name, entry, arg, cr3);
    uint64_t flags = spin_lock_irqsave(&sched_lock);
    make_runnable(t);
    spin_unlock_irqrestore(&sched_lock, flags);
    return t;
}

// Frees exited threads. Their stacks are no longer in use: a thread only joins the zombie
// list inside schedule(), and leaves its stack before sched_lock is released again.
static void reap_zombies(void)
{
    while (zombies != NULL) {
        struct thread *t = zombies;
        zombies = t->next;
        if (t->cr3 != vmm_kernel_pml4())
            vmm_free_address_space(t->cr3);
        kfree(t->stack);
        kfree(t);
    }
}

// The body of schedule(), entered with sched_lock held. Releases it before returning.
static void schedule_locked(void)
{
    struct cpu *cpu = this_cpu();
    struct thread *old = cpu->current;

    reap_zombies();

    if (old->dead) {
        old->next = zombies;
        zombies = old;
    } else if (old != cpu->idle && !old->blocked) {
        enqueue(old);   // round robin: back of the queue
    }

    struct thread *next = dequeue();
    if (next == NULL)
        next = cpu->idle;
    if (next == cpu->idle)
        idle_cpus |= 1ULL << cpu->id;
    else
        idle_cpus &= ~(1ULL << cpu->id);
    if (next == old) {
        spin_unlock(&sched_lock);
        return;
    }

    fpu_save(&old->fpu);
    fpu_restore(&next->fpu);
    if (next->fs_base != old->fs_base)
        wrmsr(MSR_FS_BASE, next->fs_base);
    cpu->current = next;
    if (next->stack != NULL)
        gdt_set_kernel_stack((uint64_t)next->stack + STACK_SIZE);
    if (next->cr3 != old->cr3)
        __asm__ volatile ("mov %0, %%cr3" : : "r"(next->cr3) : "memory");

    switch_context(&old->rsp, next->rsp);

    // We get here when a later schedule() switches back to `old`. That call took
    // sched_lock and left it to us to release.
    spin_unlock(&sched_lock);
}

void schedule(void)
{
    spin_lock(&sched_lock);
    schedule_locked();
}

// Called by thread_trampoline: a new thread finishes the schedule() call that started it.
void sched_thread_start(void)
{
    spin_unlock(&sched_lock);
}

void thread_yield(void)
{
    uint64_t flags = irq_save();
    schedule();
    irq_restore(flags);
}

const char *thread_current_name(void)
{
    return this_cpu()->current->name;
}

void thread_set_process(struct process *p)
{
    this_cpu()->current->process = p;
}

struct process *thread_current_process(void)
{
    return this_cpu()->current->process;
}

void thread_exit(void)
{
    kassert(this_cpu()->current != &boot_thread);   // kmain's thread is static and can't be freed
    cli();
    this_cpu()->current->dead = true;
    schedule();
    panic("exited thread %s was scheduled again", thread_current_name());
}
struct thread *thread_current(void)
{
    return this_cpu()->current;
}

void thread_set_cr3(uint64_t cr3)
{
    uint64_t flags = irq_save(); // stay on this cpu while cr3 and the field disagree
    this_cpu()->current->cr3 = cr3;
    __asm__ volatile ("mov %0, %%cr3" : : "r"(cr3) : "memory");
    irq_restore(flags);
}

void wait_on(struct waitq *wq, spinlock_t *lock)
{
    struct thread *t = this_cpu()->current;

    spin_lock(&sched_lock);
    if (t->wake_pending)
    {
        // woken (by a signal) before it got here: return at once, the caller checks why
        t->wake_pending = false;
        spin_unlock(&sched_lock);
        return;
    }

    t->blocked = true;
    t->waitq = wq;
    t->wait_next = wq->head;
    wq->head = t;

    // A waker needs sched_lock, which we keep until we're off this cpu, so no wakeup is lost
    // between releasing the caller's lock and falling asleep.
    spin_unlock(lock);
    schedule_locked();
    spin_lock(lock);
}

void wake_all(struct waitq *wq)
{
    uint64_t flags = spin_lock_irqsave(&sched_lock);

    while (wq->head != NULL)
    {
        struct thread *t = wq->head;
        wq->head = t->wait_next;
        t->blocked = false;
        t->waitq = NULL;
        make_runnable(t);
    }

    spin_unlock_irqrestore(&sched_lock, flags);
}

// Takes t, asleep in a wait queue, out of it and makes it runnable. sched_lock held.
static void unblock(struct thread *t)
{
    struct thread **link = &t->waitq->head;
    while (*link != t)
        link = &(*link)->wait_next;
    *link = t->wait_next;

    t->blocked = false;
    t->waitq = NULL;
    make_runnable(t);
}

void thread_wake(struct thread *t)
{
    uint64_t flags = spin_lock_irqsave(&sched_lock);

    if (t->blocked)
        unblock(t);
    else
        t->wake_pending = true;

    spin_unlock_irqrestore(&sched_lock, flags);
}

void wait_on_until(struct waitq *wq, spinlock_t *lock, uint64_t deadline)
{
    struct thread *t = this_cpu()->current; // interrupts are off: the caller holds lock

    spin_lock(&sched_lock);
    t->wake_at = deadline;
    t->timed_next = timed;
    timed = t;
    spin_unlock(&sched_lock);

    wait_on(wq, lock);

    spin_lock(&sched_lock);
    struct thread **link = &timed;
    while (*link != t)
        link = &(*link)->timed_next;
    *link = t->timed_next;
    spin_unlock(&sched_lock);
}

void sched_wake_expired(uint64_t now)
{
    spin_lock(&sched_lock);
    // one not asleep yet is skipped: it falls asleep, and the next tick wakes it
    for (struct thread *t = timed; t != NULL; t = t->timed_next)
        if (t->blocked && t->wake_at <= now)
            unblock(t);
    spin_unlock(&sched_lock);
}

int *thread_errno(void)
{
    uint64_t flags = irq_save(); // stay on this cpu while reading its current thread
    int *e = &this_cpu()->current->errno_value;
    irq_restore(flags);
    return e;
}

void thread_set_fs_base(uint64_t base)
{
    uint64_t flags = irq_save(); // the field and the msr must agree when we're switched out
    this_cpu()->current->fs_base = base;
    wrmsr(MSR_FS_BASE, base);
    irq_restore(flags);
}

uint64_t thread_fs_base(void)
{
    return this_cpu()->current->fs_base;
}

void mutex_lock(struct mutex *m)
{
    uint64_t flags = spin_lock_irqsave(&m->lock);
    while (m->held)
        wait_on(&m->wq, &m->lock); // not interruptible: holders only wait for disks
    m->held = true;
    spin_unlock_irqrestore(&m->lock, flags);
}

void mutex_unlock(struct mutex *m)
{
    uint64_t flags = spin_lock_irqsave(&m->lock);
    m->held = false;
    wake_all(&m->wq);
    spin_unlock_irqrestore(&m->lock, flags);
}
