#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/kprintf.h"
#include "mm/heap.h"
#include "mm/vmm.h"

#define STACK_SIZE 16384 // shortcut: no guard page, an overflow silently corrupts the heap; add one with per-thread mappings

struct thread {
    uint64_t rsp;           // saved stack pointer while the thread is not running
    struct thread *next;    // next thread in the run queue or the zombie list
    const char *name;
    bool dead;
    uint64_t cr3;           // physical address of this thread's PML4
    void *stack;            // NULL for the boot thread, which keeps Limine's stack
    struct process *process; // the user process this thread runs, or NULL for kernel threads
};

void switch_context(uint64_t *old_rsp, uint64_t new_rsp); // switch.S
void thread_trampoline(void);                             // switch.S

// shortcut: one run queue shared by all CPUs behind one lock; split it per CPU (with work stealing) when lock contention shows up.
// Lock order: sched_lock before heap_lock/pmm_lock, never the other way round.
static spinlock_t sched_lock = SPINLOCK_INIT;
static struct thread *queue_head, *queue_tail;   // ready to run, first in first out
static struct thread *zombies;                   // exited, waiting to be freed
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
    t->name = name;
    t->dead = false;
    t->cr3 = cr3 != 0 ? cr3 : vmm_kernel_pml4();
    t->stack = kmalloc(STACK_SIZE);
    t->process = NULL;

    // Build the stack switch_context expects: 6 saved registers, then the return address.
    uint64_t *sp = (uint64_t *)((uint8_t *)t->stack + STACK_SIZE);
    *--sp = (uint64_t)thread_trampoline; // switch_context "returns" here
    *--sp = 0;                           // rbp
    *--sp = 0;                           // rbx
    *--sp = (uint64_t)entry;             // r12
    *--sp = (uint64_t)arg;               // r13
    *--sp = 0;                           // r14
    *--sp = 0;                           // r15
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
    cpu->current = &boot_thread;
    cpu->idle = thread_alloc("idle", idle_loop, NULL, 0);   // never in the queue
}

// On an AP: the code running now, on the stack Limine gave this CPU, becomes its idle thread.
void sched_init_ap(void)
{
    struct thread *t = kmalloc(sizeof(*t));
    *t = (struct thread){ .name = "idle", .cr3 = vmm_kernel_pml4() }; // stack NULL: never freed, never enters user mode

    struct cpu *cpu = this_cpu();
    cpu->current = t;
    cpu->idle = t;

    uint64_t flags = spin_lock_irqsave(&sched_lock);
    idle_cpus |= 1ULL << cpu->id;
    spin_unlock_irqrestore(&sched_lock, flags);
}

void thread_create(const char *name, void (*entry)(void *), void *arg, uint64_t cr3)
{
    struct thread *t = thread_alloc(name, entry, arg, cr3);
    uint64_t flags = spin_lock_irqsave(&sched_lock);
    enqueue(t);
    uint64_t others = idle_cpus & ~(1ULL << this_cpu()->id);
    spin_unlock_irqrestore(&sched_lock, flags);

    if (others != 0)
        smp_reschedule(__builtin_ctzll(others)); // wake one idle cpu now instead of at its next tick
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

void schedule(void)
{
    struct cpu *cpu = this_cpu();
    struct thread *old = cpu->current;

    spin_lock(&sched_lock);
    reap_zombies();

    if (old->dead) {
        old->next = zombies;
        zombies = old;
    } else if (old != cpu->idle) {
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