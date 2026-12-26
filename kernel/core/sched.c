#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arch/cpu.h"
#include "arch/fpu.h"
#include "arch/percpu.h"
#include "arch/switch.h"
#include "arch/smp.h"
#include "core/group.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/kprintf.h"
#include "drivers/timer.h"
#include "mm/heap.h"
#include "mm/vmm.h"
#include "mm/pmm.h"

#define STACK_SIZE 16384
// Kernel stacks live in slots of their own, each an unmapped guard page and then the stack, in an
// unused part of the address space between the heap and the kernel image. Running off the bottom
// of a stack faults on the guard page and the double fault handler panics (sched_is_stack_guard).
#define STACKS_START 0xffffe00000000000ULL
#define STACK_SLOT (PAGE_SIZE + STACK_SIZE)
#ifdef __x86_64__
#define MSR_KERNEL_GS_BASE 0xC0000102 // the user's gs base while we are in the kernel
#endif

struct thread {
    uint64_t rsp;           // (sp) saved stack pointer while the thread is not running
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
    struct thread_segs segs; // a 32-bit program's, as of when the thread was switched out
    uint64_t fs_base;       // user TLS pointer (FS base msr), switched with the thread
    uint64_t wait_key;      // what it waits for in a queue that several things share: wake_key
    uint64_t wake_at;       // in wait_on_until: the timer_ns() it is woken at
    struct thread *timed_next; // in the list of threads in wait_on_until
    int errno_value;        // thread_errno()
    uint32_t cpu;           // the run queue it is in or will go to; changed under that queue's lock
    bool queued;            // in rq[cpu]'s queue (guarded by its lock)
    bool running;           // current on cpu (guarded by rq[cpu]'s lock)
    struct thread_user user; // process.c's
    uint32_t uid;           // its user, for dequeue (UINT32_MAX: the kernel); set when it leaves the cpu
    struct fpu_state fpu;  // user x87/SSE registers while the thread is switched out
};

#ifdef __x86_64__
// the registers still hold the user's: the kernel doesn't use them, but for gs, whose selector it leaves alone
static void save_segs(struct thread_segs *s)
{
    __asm__ volatile ("movw %%ds, %0\n movw %%es, %1\n movw %%fs, %2\n movw %%gs, %3" : "=m"(s->ds), "=m"(s->es), "=m"(s->fs), "=m"(s->gs));
}

// one the cpu accepts: the descriptor the thread loaded it from may be another now, and a bad selector would fault here
static uint16_t safe_selector(const struct thread_segs *s, uint16_t sel)
{
    uint16_t i = sel >> 3;
    bool ok = !(sel & 4) && (i == GDT_USER_DATA / 8 || i == GDT_USER_CODE / 8 || i == GDT_USER_CODE32 / 8
                             || (i >= GDT_TLS && i < GDT_TLS + GDT_TLS_COUNT && s->tls[i - GDT_TLS] != 0));
    return ok ? sel | 3 : 0;
}

// t's segments into this cpu, interrupts off. After a 32-bit thread also a 64-bit one's, so nothing of the other stays
static void load_segs(struct cpu *cpu, const struct thread *t)
{
    const struct thread_segs *s = &t->segs;
    for (int i = 0; i < GDT_TLS_COUNT; i++)
        cpu->gdt[GDT_TLS + i] = s->tls[i];
    // loading gs changes the base in use, which is ours: swapped, it is the user's
    __asm__ volatile ("movw %w0, %%ds\n movw %w1, %%es\n movw %w2, %%fs\n swapgs\n movw %w3, %%gs\n swapgs" : :
                      "r"((uint32_t)safe_selector(s, s->ds)), "r"((uint32_t)safe_selector(s, s->es)),
                      "r"((uint32_t)safe_selector(s, s->fs)), "r"((uint32_t)safe_selector(s, s->gs)) : "memory");
    if (safe_selector(s, s->fs) == 0) // AMD's processors keep the old base with a null selector
        wrmsr(MSR_FS_BASE, t->fs_base);
    if (safe_selector(s, s->gs) == 0)
        wrmsr(MSR_KERNEL_GS_BASE, 0);
}

#else // no other cpu we run on has segments
static void save_segs(struct thread_segs *s) { (void)s; }
static void load_segs(struct cpu *cpu, const struct thread *t) { (void)cpu, (void)t; }
#endif

bool thread_asleep(const struct thread *t)
{
    return __atomic_load_n(&t->blocked, __ATOMIC_RELAXED);
}

struct thread_user *thread_user(struct thread *t)
{
    return &t->user;
}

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
    uint32_t last_uid;            // whose thread ran last
    struct thread *zombies;       // exited on this cpu, waiting to be freed
    uint64_t since;               // when the last schedule() here was (timer_ns), 0: none yet
    uint64_t busy_ns, idle_ns;    // before that
    bool idle;                    // its idle thread runs since then; idle_cpus is cleared before that ends
};
static struct runq rqs[MAX_CPUS];
static spinlock_t waitq_lock = SPINLOCK_INIT_LEVEL(LOCK_WAITQ);
static struct thread *timed;      // in wait_on_until, linked through timed_next
// no thread in timed wakes before this (atomic; it may be earlier than any, which costs one early
// interrupt): every cpu arms its timer for it, so it fires whichever cpus sleep (M26b)
static uint64_t timed_earliest = UINT64_MAX;
static uint64_t idle_cpus;        // bit n: cpu n runs its idle thread (atomic; a hint for others)
static uint64_t online_cpus;      // bit n: cpu n schedules

// kmain. shortcut: it and the APs' idle threads keep the stacks Limine gave them, with no guard
// page; move them onto stack_alloc() stacks if one of them ever overflows
static struct thread boot_thread;

// Freed stacks stay mapped and are reused: freeing one happens in schedule(), with a run queue
// lock held, where vmm_unmap (a TLB shootdown) can't be. shortcut: the pages of the most stacks
// ever in use at once are never given back; unmap free stacks from a thread if that matters.
static spinlock_t stacks_lock = SPINLOCK_INIT_LEVEL(LOCK_HEAP);
static void *free_stacks;           // linked through their first word
static uint64_t stack_slots;        // slots handed out so far

static void *stack_alloc(void)
{
    uint64_t flags = spin_lock_irqsave(&stacks_lock);
    void *stack = free_stacks;
    uint64_t slot = stack_slots;
    if (stack != NULL)
        free_stacks = *(void **)stack;
    else
        stack_slots++;
    spin_unlock_irqrestore(&stacks_lock, flags);

    if (stack == NULL) {
        stack = (void *)(STACKS_START + slot * STACK_SLOT + PAGE_SIZE);
        for (uint64_t off = 0; off < STACK_SIZE; off += PAGE_SIZE)
            vmm_map((uint64_t)stack + off, pmm_alloc(), PTE_WRITE | PTE_NX);
    }
    return stack;
}

static void stack_free(void *stack)
{
    uint64_t flags = spin_lock_irqsave(&stacks_lock);
    *(void **)stack = free_stacks;
    free_stacks = stack;
    spin_unlock_irqrestore(&stacks_lock, flags);
}

bool sched_is_stack_guard(uint64_t addr)
{
    uint64_t slots = __atomic_load_n(&stack_slots, __ATOMIC_RELAXED);
    return addr >= STACKS_START && addr < STACKS_START + slots * STACK_SLOT
        && (addr - STACKS_START) % STACK_SLOT < PAGE_SIZE;
}

uint64_t sched_stack_pages(void)
{
    return __atomic_load_n(&stack_slots, __ATOMIC_RELAXED) * (STACK_SIZE / PAGE_SIZE);
}

uint64_t sched_running_ns(void)
{
    uint64_t flags = irq_save(); // stay on this cpu
    uint64_t ns = timer_ns() - rqs[this_cpu()->id].since;
    irq_restore(flags);
    return ns;
}

size_t sched_format_stat(char *buf, size_t size)
{
    uint64_t sum[2] = { 0 }, all[MAX_CPUS][2], now = timer_ns();
    for (uint32_t c = 0; c < MAX_CPUS; c++)
    {
        struct runq *rq = &rqs[c];
        uint64_t flags = spin_lock_irqsave(&rq->lock);
        uint64_t rest = rq->since != 0 && now > rq->since ? now - rq->since : 0; // an idle cpu may sleep for long
        all[c][0] = rq->busy_ns + (rq->idle ? 0 : rest);
        all[c][1] = rq->idle_ns + (rq->idle ? rest : 0);
        spin_unlock_irqrestore(&rq->lock, flags);
        sum[0] += all[c][0], sum[1] += all[c][1];
    }
    const uint64_t tick = 10000000; // Linux's 1/100 s
    size_t n = ksnprintf(buf, size, "cpu  %lu 0 0 %lu 0 0 0 0 0 0\n", sum[0] / tick, sum[1] / tick);
    for (uint32_t c = 0; c < MAX_CPUS; c++)
        if (__atomic_load_n(&online_cpus, __ATOMIC_RELAXED) >> c & 1 && n < size)
            n += ksnprintf(buf + n, size - n, "cpu%u %lu 0 0 %lu 0 0 0 0 0 0\n", c, all[c][0] / tick, all[c][1] / tick);
    return n;
}

uint32_t sched_cpus(void)
{
    return (uint32_t)__builtin_popcountll(__atomic_load_n(&online_cpus, __ATOMIC_RELAXED));
}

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

// The first waiting thread of another user than the one that ran last, if there is one (M55a): users take turns, and
// so do each user's threads, so one user's 16 compilers leave the other's desktop half the cpu.
// M60a: with resource groups about, of the group that had least cpu time for its weight, and only then of another user. The
// kernel's own threads go first. shortcut: each cpu weighs what waits there; busy threads still move between cpus by steal
static struct thread *lightest(struct runq *rq, struct thread **before)
{
    struct thread *best = NULL;
    uint64_t least = 0;
    for (struct thread *t = rq->head, *b = NULL; t != NULL; b = t, t = t->next)
    {
        uint64_t v = t->process != NULL ? group_vtime(t->process->group) : 0;
        if (best == NULL || v < least || (best->process != NULL && t->process != NULL && t->process->group == best->process->group
                                          && best->uid == rq->last_uid && t->uid != rq->last_uid))
            best = t, least = v, *before = b;
        if (t->process == NULL)
            break;
    }
    return best;
}

// shortcut: equal shares per cpu, and three busy users only take turns about evenly; add weights and run times when
// someone needs a guaranteed share
static struct thread *dequeue(struct runq *rq)
{
    struct thread *t = rq->head, *before = NULL;
    if (groups_exist())
        t = lightest(rq, &before);
    else
        while (t != NULL && t->uid == rq->last_uid)
            before = t, t = t->next;
    if (t == NULL)
        t = rq->head, before = NULL;
    if (t != NULL) {
        if (before != NULL)
            before->next = t->next;
        else
            rq->head = t->next;
        if (rq->tail == t)
            rq->tail = before;
        rq->len--;
        t->queued = false;
    }
    return t;
}

static struct thread *first_not_of(const struct runq *rq, uint32_t uid)
{
    struct thread *t = rq->head;
    while (t != NULL && t->uid == uid)
        t = t->next;
    return t;
}

// a thread from another cpu's queue for this one, or NULL; other: only one of another user than this cpu's last thread's.
// Called with this cpu's queue locked.
static struct thread *steal(uint32_t me, bool other)
{
    for (uint32_t i = 1; i < MAX_CPUS; i++)
    {
        uint32_t c = (me + i) % MAX_CPUS;
        struct runq *rq = &rqs[c];
        if (!(online_cpus & 1ULL << c) || __atomic_load_n(&rq->len, __ATOMIC_RELAXED) == 0
            || !spin_trylock(&rq->lock))
            continue;
        struct thread *t = NULL;
        if (!other)
            t = dequeue(rq); // a queued thread is off its cpu (whose lock we now hold)
        else if (first_not_of(rq, rqs[me].last_uid) != NULL)
        {
            uint32_t last = rq->last_uid;
            rq->last_uid = rqs[me].last_uid; // dequeue then takes that one
            t = dequeue(rq);
            rq->last_uid = last;
        }
        if (t != NULL)
            __atomic_store_n(&t->cpu, me, __ATOMIC_RELEASE); // make_runnable may be reading it
        spin_unlock(&rq->lock);
        if (t != NULL)
            return t;
    }
    return NULL;
}

static struct thread *thread_alloc(const char *name, void (*entry)(void *), void *arg, uint64_t cr3)
{
    struct thread *t = kmalloc(sizeof(*t));
    *t = (struct thread){ .name = name, .uid = UINT32_MAX, .cr3 = cr3 != 0 ? cr3 : vmm_kernel_pml4(), .stack = stack_alloc() };
    t->fpu = fpu_default;

    t->rsp = switch_first_stack((uint8_t *)t->stack + STACK_SIZE, entry, arg);
    return t;
}

void sched_idle(void)
{
    for (;;) {
        // a thread that an interrupt woke on this cpu, which may not get a reschedule IPI (before
        // smp_init) nor, tickless, a timer interrupt (M26b). No interrupt slips in between
        cli();
        schedule();
        irq_wait();
    }
}

static void idle_loop(void *arg)
{
    (void)arg;
    sched_idle();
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
        rqs[i].lock = (spinlock_t)SPINLOCK_INIT_LEVEL(LOCK_RUNQ);
    cpu_set_current(cpu, &boot_thread);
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
    cpu_set_current(cpu, t);
    cpu->idle = t;

    __atomic_fetch_or(&idle_cpus, 1ULL << cpu->id, __ATOMIC_SEQ_CST);
    __atomic_fetch_or(&online_cpus, 1ULL << cpu->id, __ATOMIC_SEQ_CST);
}

// Puts t, which is neither running nor queued, in a run queue: an idle cpu's if there is one
// (prefer if that one is idle), else prefer's. The cpu is woken now instead of at its next tick.
// Only one caller at a time per thread: wakers hold waitq_lock, a new thread is the creator's.
static void make_runnable(struct thread *t, uint32_t prefer)
{
    // t may still be switching out on t->cpu; once we hold its queue lock it is off that cpu.
    // If t saw it wasn't blocked any more, it queued itself, and another cpu may have stolen it
    // (changing t->cpu) before we got the lock: look again on its new cpu.
    struct runq *rq;
    for (;;)
    {
        uint32_t c = __atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE);
        rq = &rqs[c];
        spin_lock(&rq->lock);
        if (t->cpu == c)
            break;
        spin_unlock(&rq->lock);
    }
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
    if (t->queued || t->running || t->dead)
        panic("make_runnable: thread %s is already queued, running or dead", t->name);
    enqueue(rq, t);
    // taken: the next thread goes to another idle cpu, not to this one before it wakes
    __atomic_fetch_and(&idle_cpus, ~(1ULL << target), __ATOMIC_SEQ_CST);
    spin_unlock(&rq->lock);
    // this cpu too: an interrupt that wakes a thread on an idle cpu returns to the idle loop,
    // and the IPI arrives once it has, instead of the next tick
    if (idle & 1ULL << target)
        smp_reschedule(target);
}

struct thread *thread_create(const char *name, void (*entry)(void *), void *arg, uint64_t cr3)
{
    struct thread *t = thread_alloc(name, entry, arg, cr3);
    if (cr3 != 0 && thread_current_process() != NULL)
        t->uid = process_uid(thread_current_process()); // a fork's or a thread's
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
            vmm_put_address_space(t->cr3); // the process's other threads may still use it
        stack_free(t->stack);
        kfree(t);
    }
}

// Frees what ended threads left on every cpu: an idle one does it only when it next has work. A cpu holds its queue's
// lock until it has switched away from a dead thread, so none of these is still in use.
void sched_reap_all(void)
{
    for (int i = 0; i < MAX_CPUS; i++)
    {
        uint64_t flags = spin_lock_irqsave(&rqs[i].lock);
        reap_zombies(&rqs[i]);
        spin_unlock_irqrestore(&rqs[i].lock, flags);
    }
}

// The body of schedule(), entered with this cpu's queue lock held. Releases it before returning.
static void schedule_locked(void)
{
    struct cpu *cpu = this_cpu();
    struct runq *rq = &rqs[cpu->id];
    struct thread *old = cpu->current;

    // never sleep or switch holding a lock (DEVELOPMENT.md §5): the switched-to thread can't release it
    if (!locks_held_only_runq())
        panic("schedule() in thread %s with a spinlock held", old->name);

    reap_zombies(rq);

    uint64_t now = timer_ns();
    if (rq->since == 0)
        ;
    else if (old == cpu->idle)
        rq->idle_ns += now - rq->since;
    else
    {
        rq->busy_ns += now - rq->since;
        if (!old->dead && old->process != NULL) // a dead thread's process may be gone
            process_charge(old->process, now - rq->since);
    }
    rq->since = now;

    if (!old->dead)
        old->uid = old->process != NULL ? process_uid(old->process) : UINT32_MAX;
    if (old->dead) {
        old->next = rq->zombies;
        rq->zombies = old;
    } else if (old != cpu->idle && !old->blocked) {
        enqueue(rq, old);   // round robin: back of the queue
    }

    struct thread *next = dequeue(rq);
    if (next != NULL && next != old && next->uid == rq->last_uid) {
        // only one user's threads wait here: another user's may wait at another cpu
        struct thread *t = steal(cpu->id, true);
        if (t != NULL) {
            enqueue(rq, next);
            next = t;
        }
    }
    if (next == old) {
        // only the thread that yielded is runnable here: run another cpu's waiting thread if
        // there is one, or a cpu with one busy thread never shares the others' work
        struct thread *t = steal(cpu->id, false);
        if (t != NULL) {
            enqueue(rq, old);
            next = t;
        }
    }
    if (next == NULL)
        next = steal(cpu->id, false);
    if (next == NULL)
        next = cpu->idle;
    rq->last_uid = next->uid;
    rq->idle = next == cpu->idle;
    if (next == cpu->idle)
        __atomic_fetch_or(&idle_cpus, 1ULL << cpu->id, __ATOMIC_SEQ_CST);
    else
        __atomic_fetch_and(&idle_cpus, ~(1ULL << cpu->id), __ATOMIC_SEQ_CST);

    // tickless: an idle cpu sleeps until the earliest timed waiter (or an IPI); a busy one also
    // gets a timer interrupt after a slice, to give the next thread its turn
    uint64_t at = __atomic_load_n(&timed_earliest, __ATOMIC_ACQUIRE);
    if (next != cpu->idle) {
        uint64_t slice_end = timer_ns() + timer_slice_ns();
        at = slice_end < at ? slice_end : at;
    }
    timer_arm(at);
    if (next == old) {
        spin_unlock(&rq->lock);
        return;
    }
    if (next->running || next->dead)
        panic("schedule: thread %s is running on another cpu or dead", next->name);
    old->running = false;
    next->running = true;

    fpu_save(&old->fpu);
    fpu_restore(&next->fpu);
    if (TLS_SET_BY_USER)
        old->fs_base = tls_get();
    if (old->segs.compat)
        save_segs(&old->segs);
    if (old->segs.compat || next->segs.compat)
        load_segs(cpu, next);
    else if (next->fs_base != old->fs_base)
        tls_set(next->fs_base);
    cpu_set_current(cpu, next);
    if (next->stack != NULL)
        cpu_set_kernel_stack((uint64_t)next->stack + STACK_SIZE);
    if (next->cr3 != old->cr3)
        page_table_load(next->cr3);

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
    return cpu_current()->name;
}

void thread_set_process(struct process *p)
{
    cpu_current()->process = p;
}

struct process *thread_current_process(void)
{
    return cpu_current()->process;
}

void thread_exit(void)
{
    kassert(cpu_current() != &boot_thread);   // kmain's thread is static and can't be freed
    cli();
    cpu_current()->dead = true;
    schedule();
    panic("exited thread %s was scheduled again", thread_current_name());
}
struct thread *thread_current(void)
{
    return cpu_current();
}

void thread_set_cr3(uint64_t cr3)
{
    uint64_t flags = irq_save(); // stay on this cpu while cr3 and the field disagree
    cpu_current()->cr3 = cr3;
    page_table_load(cr3);
    irq_restore(flags);
}

void wait_on(struct waitq *wq, spinlock_t *lock)
{
    struct thread *t = cpu_current();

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

static void wake_one(struct waitq *wq) // the one that has waited longest
{
    uint64_t flags = spin_lock_irqsave(&waitq_lock);
    struct thread *t = wq->head;
    while (t != NULL && t->wait_next != NULL)
        t = t->wait_next;
    if (t != NULL)
        unblock(t);
    spin_unlock_irqrestore(&waitq_lock, flags);
}

void wake_key(struct waitq *wq, uint64_t key)
{
    uint64_t flags = spin_lock_irqsave(&waitq_lock);
    for (struct thread *t = wq->head, *next; t != NULL; t = next)
    {
        next = t->wait_next;
        if (t->wait_key == key)
            unblock(t);
    }
    spin_unlock_irqrestore(&waitq_lock, flags);
}

void thread_wake(struct thread *t)
{
    uint64_t flags = spin_lock_irqsave(&waitq_lock);

    if (t->blocked)
        unblock(t);
    else
    {
        t->wake_pending = true;
        // busy in user mode or in a virtual machine: without other work there, its cpu may have no timer set that would end that
        if (t != cpu_current() && __atomic_load_n(&t->running, __ATOMIC_ACQUIRE))
            smp_reschedule(__atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE));
    }

    spin_unlock_irqrestore(&waitq_lock, flags);
}

void wait_on_until(struct waitq *wq, spinlock_t *lock, uint64_t deadline)
{
    struct thread *t = cpu_current(); // interrupts are off: the caller holds lock

    spin_lock(&waitq_lock);
    t->wake_at = deadline;
    t->timed_next = timed;
    timed = t;
    if (deadline < timed_earliest) // wait_on's schedule() arms this cpu's timer for it
        __atomic_store_n(&timed_earliest, deadline, __ATOMIC_RELEASE);
    spin_unlock(&waitq_lock);

    wait_on(wq, lock);

    spin_lock(&waitq_lock);
    struct thread **link = &timed;
    while (*link != t)
        link = &(*link)->timed_next;
    *link = t->timed_next;
    spin_unlock(&waitq_lock);
}

void wait_on_key(struct waitq *wq, spinlock_t *lock, uint64_t deadline, uint64_t key)
{
    cpu_current()->wait_key = key;
    wait_on_until(wq, lock, deadline);
}

void sched_wake_expired(uint64_t now)
{
    spin_lock(&waitq_lock);
    // one not asleep yet is skipped, but its deadline stays in timed_earliest: when it falls
    // asleep, its schedule() arms the timer for a deadline already past, which wakes it at once
    uint64_t earliest = UINT64_MAX;
    for (struct thread *t = timed; t != NULL; t = t->timed_next) {
        if (t->blocked && t->wake_at <= now)
            unblock(t);
        else if (t->wake_at < earliest)
            earliest = t->wake_at;
    }
    __atomic_store_n(&timed_earliest, earliest, __ATOMIC_RELEASE);
    spin_unlock(&waitq_lock);
}

int *thread_errno(void)
{
    uint64_t flags = irq_save(); // stay on this cpu while reading its current thread
    int *e = &cpu_current()->errno_value;
    irq_restore(flags);
    return e;
}

struct thread_segs thread_get_segs(void)
{
    uint64_t flags = irq_save();
    struct thread *t = cpu_current();
    if (t->segs.compat)
        save_segs(&t->segs);
    struct thread_segs s = t->segs;
    irq_restore(flags);
    return s;
}

void thread_set_segs(const struct thread_segs *s)
{
    uint64_t flags = irq_save();
    struct thread *t = cpu_current();
    t->segs = *s;
    load_segs(this_cpu(), t);
    irq_restore(flags);
}

void thread_set_fs_base(uint64_t base)
{
    uint64_t flags = irq_save(); // the field and the msr must agree when we're switched out
    cpu_current()->fs_base = base;
    tls_set(base);
    irq_restore(flags);
}

uint64_t thread_fs_base(void)
{
    return TLS_SET_BY_USER ? tls_get() : cpu_current()->fs_base;
}

#define MUTEX_SPIN_NS 100000

// Waits, without the lock, for as long as the holder runs on another cpu, MUTEX_SPIN_NS at most. The holder may let go
// and end meanwhile: what is read of it then is stale (the heap never unmaps memory), which only ends the wait early or late.
static void mutex_spin(struct mutex *m)
{
    struct thread *owner = __atomic_load_n(&m->owner, __ATOMIC_ACQUIRE);
    uint64_t until = timer_ns() + MUTEX_SPIN_NS;
    while (owner != NULL && __atomic_load_n(&m->owner, __ATOMIC_ACQUIRE) == owner && __atomic_load_n(&owner->running, __ATOMIC_ACQUIRE)
           && timer_ns() < until)
        cpu_relax();
}

void mutex_lock(struct mutex *m)
{
    if (__atomic_load_n(&m->held, __ATOMIC_RELAXED))
        mutex_spin(m);
    uint64_t flags = spin_lock_irqsave(&m->lock);
    while (m->held)
        wait_on(&m->wq, &m->lock); // not interruptible: holders only wait for disks
    m->held = true;
    __atomic_store_n(&m->owner, cpu_current(), __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&m->lock, flags);
}

void mutex_unlock(struct mutex *m)
{
    uint64_t flags = spin_lock_irqsave(&m->lock);
    m->held = false;
    __atomic_store_n(&m->owner, NULL, __ATOMIC_RELEASE);
    if (m->wq.head != NULL) // nobody joins it without m->lock
        wake_one(&m->wq); // whoever takes the lock before it wakes the next one in turn
    spin_unlock_irqrestore(&m->lock, flags);
}
