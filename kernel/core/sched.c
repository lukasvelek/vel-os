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
    uint32_t cpu;           // the run queue it is in or will go to; changed under that queue's lock
    bool queued;            // in rq[cpu]'s queue (guarded by its lock)
    bool running;           // current on cpu (guarded by rq[cpu]'s lock)
    struct fpu_state fpu;  // user x87/SSE registers while the thread is switched out
};

void switch_context(uint64_t *old_rsp, uint64_t new_rsp); // switch.S
void thread_trampoline(void);                             // switch.S

// One run queue per CPU, each behind its own lock. A CPU runs its own queue round robin; when it
// is empty it takes a thread from another CPU's queue (only with spin_trylock, so two CPUs never
// wait for each other's queues). A woken or new thread goes to an idle CPU if there is one.
// schedule() holds its CPU's queue lock across switch_context; the thread switched to releases it.
//
// Lock order: subsystem locks (pipes, tty, processes) → waitq_lock → a run queue lock →
// heap_lock/pmm_lock. waitq_lock guards every wait queue, the blocked/wake_pending/waitq fields
// and the timed list, so wakers (one at a time) are the only ones that move a blocked thread.
// Holding a run queue lock, take another only with spin_trylock.
struct runq {
    spinlock_t lock;
    struct thread *head, *tail;   // ready to run, first in first out
    uint32_t len;
    struct thread *zombies;       // exited on this cpu, waiting to be freed
};
static struct runq rqs[MAX_CPUS];
static spinlock_t waitq_lock = SPINLOCK_INIT;
static struct thread *timed;      // in wait_on_until, linked through timed_next
static uint64_t idle_cpus;        // bit n: cpu n runs its idle thread (atomic; a hint for others)
static uint64_t online_cpus;      // bit n: cpu n schedules

static struct thread boot_thread;   // kmain

static struct runq *this_rq(void)
{
    return &rqs[this_cpu()->id];
}

static void enqueue(struct runq *rq, struct thread *t)
{
    t->next = NULL;
    t->queued = true;
    if (rq->tail != NULL)
        rq->tail->next = t;
    else
        rq->head = t;
    rq->tail = t;
    rq->len++;
}

static struct thread *dequeue(struct runq *rq)
{
    struct thread *t = rq->head;
    if (t != NULL) {
        rq->head = t->next;
        if (rq->head == NULL)
            rq->tail = NULL;
        rq->len--;
        t->queued = false;
    }
    return t;
}

// a thread from another cpu's queue for this one, or NULL. Called with this cpu's queue locked.
static struct thread *steal(uint32_t me)
{
    for (uint32_t i = 1; i < MAX_CPUS; i++)
    {
        uint32_t c = (me + i) % MAX_CPUS;
        struct runq *rq = &rqs[c];
        if (!(online_cpus & 1ULL << c) || __atomic_load_n(&rq->len, __ATOMIC_RELAXED) == 0
            || !spin_trylock(&rq->lock))
            continue;
        struct thread *t = dequeue(rq); // a queued thread is off its cpu (whose lock we now hold)
        if (t != NULL)
            t->cpu = me;
        spin_unlock(&rq->lock);
        if (t != NULL)
            return t;
    }
    return NULL;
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
    boot_thread.cpu = cpu->id;
    boot_thread.running = true;
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        rqs[i].lock = (spinlock_t)SPINLOCK_INIT;
    cpu->current = &boot_thread;
    cpu->idle = thread_alloc("idle", idle_loop, NULL, 0);   // never in the queue
    cpu->idle->cpu = cpu->id;
    __atomic_fetch_or(&online_cpus, 1ULL << cpu->id, __ATOMIC_SEQ_CST);
}

// On an AP: the code running now, on the stack Limine gave this CPU, becomes its idle thread.
void sched_init_ap(void)
{
    struct thread *t = kmalloc(sizeof(*t));
    *t = (struct thread){ .name = "idle", .cr3 = vmm_kernel_pml4() }; // stack NULL: never freed, never enters user mode
    t->fpu = fpu_default;

    struct cpu *cpu = this_cpu();
    t->cpu = cpu->id;
    t->running = true;
    cpu->current = t;
    cpu->idle = t;

    __atomic_fetch_or(&idle_cpus, 1ULL << cpu->id, __ATOMIC_SEQ_CST);
    __atomic_fetch_or(&online_cpus, 1ULL << cpu->id, __ATOMIC_SEQ_CST);
}

// Puts t, which is neither running nor queued, in a run queue: an idle cpu's if there is one
// (prefer if that one is idle), else prefer's. The cpu is woken now instead of at its next tick.
// Only one caller at a time per thread: wakers hold waitq_lock, a new thread is the creator's.
static void make_runnable(struct thread *t, uint32_t prefer)
{
    // t may still be switching out on t->cpu; once we hold its queue lock it is off that cpu
    struct runq *rq = &rqs[t->cpu];
    spin_lock(&rq->lock);
    if (t->queued || t->running) // it saw it wasn't blocked before it slept: still on its cpu
    {
        spin_unlock(&rq->lock);
        return;
    }
    uint64_t idle = __atomic_load_n(&idle_cpus, __ATOMIC_RELAXED);
    uint32_t target = idle & 1ULL << prefer ? prefer : idle != 0 ? (uint32_t)__builtin_ctzll(idle) : prefer;
    if (target != t->cpu)
    {
        spin_unlock(&rq->lock);
        rq = &rqs[target];
        spin_lock(&rq->lock);
        t->cpu = target;
    }
    enqueue(rq, t);
    spin_unlock(&rq->lock);
    // this cpu too: an interrupt that wakes a thread on an idle cpu returns to the idle loop,
    // and the IPI arrives once it has, instead of the next tick
    if (idle & 1ULL << target)
        smp_reschedule(target);
}

struct thread *thread_create(const char *name, void (*entry)(void *), void *arg, uint64_t cr3)
{
    struct thread *t = thread_alloc(name, entry, arg, cr3);
    uint64_t flags = irq_save();
    t->cpu = this_cpu()->id;
    make_runnable(t, t->cpu);
    irq_restore(flags);
    return t;
}

// Frees threads that exited on this cpu. Their stacks are no longer in use: a thread only joins
// the zombie list inside schedule(), and leaves its stack before the queue lock is released again.
static void reap_zombies(struct runq *rq)
{
    while (rq->zombies != NULL) {
        struct thread *t = rq->zombies;
        rq->zombies = t->next;
        if (t->cr3 != vmm_kernel_pml4())
            vmm_free_address_space(t->cr3);
        kfree(t->stack);
        kfree(t);
    }
}

// The body of schedule(), entered with this cpu's queue lock held. Releases it before returning.
static void schedule_locked(void)
{
    struct cpu *cpu = this_cpu();
    struct runq *rq = &rqs[cpu->id];
    struct thread *old = cpu->current;

    reap_zombies(rq);

    if (old->dead) {
        old->next = rq->zombies;
        rq->zombies = old;
    } else if (old != cpu->idle && !old->blocked) {
        enqueue(rq, old);   // round robin: back of the queue
    }

    struct thread *next = dequeue(rq);
    if (next == NULL)
        next = steal(cpu->id);
    if (next == NULL)
        next = cpu->idle;
    if (next == cpu->idle)
        __atomic_fetch_or(&idle_cpus, 1ULL << cpu->id, __ATOMIC_SEQ_CST);
    else
        __atomic_fetch_and(&idle_cpus, ~(1ULL << cpu->id), __ATOMIC_SEQ_CST);
    if (next == old) {
        spin_unlock(&rq->lock);
        return;
    }
    old->running = false;
    next->running = true;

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

    // We get here when a later schedule() switches back to `old`, maybe on another cpu. That
    // call took its cpu's queue lock and left it to us to release.
    spin_unlock(&this_rq()->lock);
}

void schedule(void)
{
    spin_lock(&this_rq()->lock);
    schedule_locked();
}

// Called by thread_trampoline: a new thread finishes the schedule() call that started it.
void sched_thread_start(void)
{
    spin_unlock(&this_rq()->lock);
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

    spin_lock(&waitq_lock);
    if (t->wake_pending)
    {
        // woken (by a signal) before it got here: return at once, the caller checks why
        t->wake_pending = false;
        spin_unlock(&waitq_lock);
        return;
    }

    t->blocked = true;
    t->waitq = wq;
    t->wait_next = wq->head;
    wq->head = t;

    // A waker needs our queue lock to make us runnable, and we take it before letting go of
    // waitq_lock and keep it until we're off this cpu, so no wakeup is lost on the way to sleep.
    spin_unlock(lock);
    spin_lock(&this_rq()->lock);
    spin_unlock(&waitq_lock);
    schedule_locked();
    spin_lock(lock);
}

void wake_all(struct waitq *wq)
{
    uint64_t flags = spin_lock_irqsave(&waitq_lock);

    while (wq->head != NULL)
    {
        struct thread *t = wq->head;
        wq->head = t->wait_next;
        t->blocked = false;
        t->waitq = NULL;
        make_runnable(t, t->cpu);
    }

    spin_unlock_irqrestore(&waitq_lock, flags);
}

// Takes t, asleep in a wait queue, out of it and makes it runnable. waitq_lock held.
static void unblock(struct thread *t)
{
    struct thread **link = &t->waitq->head;
    while (*link != t)
        link = &(*link)->wait_next;
    *link = t->wait_next;

    t->blocked = false;
    t->waitq = NULL;
    make_runnable(t, t->cpu);
}

void thread_wake(struct thread *t)
{
    uint64_t flags = spin_lock_irqsave(&waitq_lock);

    if (t->blocked)
        unblock(t);
    else
        t->wake_pending = true;

    spin_unlock_irqrestore(&waitq_lock, flags);
}

void wait_on_until(struct waitq *wq, spinlock_t *lock, uint64_t deadline)
{
    struct thread *t = this_cpu()->current; // interrupts are off: the caller holds lock

    spin_lock(&waitq_lock);
    t->wake_at = deadline;
    t->timed_next = timed;
    timed = t;
    spin_unlock(&waitq_lock);

    wait_on(wq, lock);

    spin_lock(&waitq_lock);
    struct thread **link = &timed;
    while (*link != t)
        link = &(*link)->timed_next;
    *link = t->timed_next;
    spin_unlock(&waitq_lock);
}

void sched_wake_expired(uint64_t now)
{
    spin_lock(&waitq_lock);
    // one not asleep yet is skipped: it falls asleep, and the next tick wakes it
    for (struct thread *t = timed; t != NULL; t = t->timed_next)
        if (t->blocked && t->wake_at <= now)
            unblock(t);
    spin_unlock(&waitq_lock);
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
