#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arch/x86_64/cpu.h"
#include "core/sched.h"
#include "core/kprintf.h"
#include "mm/heap.h"

#define STACK_SIZE 16384 // shortcut: no guard page, an overflow silently corrupts the heap; add one with per-thread mappings

struct thread {
    uint64_t rsp;           // saved stack pointer while the thread is not running
    struct thread *next;    // circular list of all threads
    const char *name;
    bool dead;
    void *stack;            // NULL for the boot thread, which keeps Limine's stack
};

void switch_context(uint64_t *old_rsp, uint64_t new_rsp); // switch.S
void thread_trampoline(void);                             // switch.S

static struct thread boot_thread;
static struct thread *current;

void sched_init(void)
{
    boot_thread.name = "kmain";
    boot_thread.next = &boot_thread;
    current = &boot_thread;
}

void thread_create(const char *name, void (*entry)(void *), void *arg)
{
    struct thread *t = kmalloc(sizeof(*t));
    t->name = name;
    t->dead = false;
    t->stack = kmalloc(STACK_SIZE);

    // build the stack siwtch_context expects: 6 saved registers, then the return address
    uint64_t *sp = (uint64_t *)((uint8_t *)t->stack + STACK_SIZE);
    *--sp = (uint64_t)thread_trampoline; // switch_context "returns" here
    *--sp = 0;                           // rbp
    *--sp = 0;                           // rbx
    *--sp = (uint64_t)entry;             // r12
    *--sp = (uint64_t)arg;               // r13
    *--sp = 0;                           // r14
    *--sp = 0;                           // r15
    t->rsp = (uint64_t)sp;

    uint64_t flags = irq_save();
    t->next = current->next;
    current->next = t;
    irq_restore(flags);
}

void schedule(void)
{
    // free threads that have exited. never the current one we may still be on its stack.
    struct thread *prev = current;

    while (prev->next != current)
    {
        struct thread *t = prev->next;

        if (t->dead)
        {
            prev->next = t->next;
            kfree(t->stack);
            kfree(t);
        }
        else
        {
            prev = t;
        }
    }

    struct thread *next = current->next; // round robin
    if (next == current)
        return;

    struct thread *old = current;
    current = next;
    switch_context(&old->rsp, next->rsp);
}

void thread_yield(void)
{
    uint64_t flags = irq_save();

    schedule();
    irq_restore(flags);
}

void thread_exit(void)
{
    cli();
    current->dead = true;
    schedule();
    panic("exited thread %s was scheduled again", current->name);
}