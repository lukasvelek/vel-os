#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "core/spinlock.h"

struct thread;
struct process;

void sched_init(void); // turns the running code (kmain) into the first thread
void sched_init_ap(void); // on another cpu: turns the running code into its idle thread
__attribute__((noreturn)) void sched_idle(void); // what an idle thread runs
// cr3 = address space to run in (0 = kernel only).
struct thread *thread_create(const char *name, void (*entry)(void *), void *arg, uint64_t cr3);

// What a thread of a user process has of its own (M26b); process.c owns it, under process_lock
// unless it says otherwise.
struct thread_user {
    int64_t tid;            // the main thread's is the pid
    uint64_t blocked;       // bit n: signal n waits; only the thread itself touches it
    uint64_t pending;       // bit n: signal n sent to this thread (tgkill); changed with __atomic
    int64_t restart_nr;     // a restartable call that just failed with EINTR (SA_RESTART runs it again), or -1
    struct thread *next;    // in its process's list of threads
};
struct thread_user *thread_user(struct thread *t);
struct thread *thread_current(void);
const char *thread_current_name(void);
void thread_set_process(struct process *p); // marks the current thread as running p
struct process *thread_current_process(void); // NULL in kernel threads
void thread_set_cr3(uint64_t cr3); // switches the current thread to another address space
void thread_set_fs_base(uint64_t base); // the current thread's user TLS pointer
uint64_t thread_fs_base(void);
void thread_yield(void);
__attribute__((noreturn)) void thread_exit(void);
void schedule(void); // switch to the next thread; call with interrupts disabled
// The timer interrupt (interrupts off): wakes wait_on_until sleepers whose deadline is <= now.
void sched_wake_expired(uint64_t now);
int *thread_errno(void); // the current thread's errno, for vendored code that sets one (lwIP's sockets)
bool sched_is_stack_guard(uint64_t addr); // addr is in the guard page below a kernel thread stack
uint64_t sched_stack_pages(void);         // pages kernel stacks hold, in use or kept for reuse

// Wait queues. A thread sleeps in one until it is woken; it then re-checks what it waits for.
struct waitq {
    struct thread *head; // guarded by waitq_lock (sched.c)
};

#define WAITQ_INIT { NULL }

// Sleeps on wq. Call with lock held (taken with spin_lock_irqsave) after finding that the
// condition isn't met yet; lock is released while asleep and held again on return.
// May return early (thread_wake), so always call it in a loop.
void wait_on(struct waitq *wq, spinlock_t *lock);
// wait_on that also returns once timer_ns() reaches deadline (a one-shot timer: within microseconds)
void wait_on_until(struct waitq *wq, spinlock_t *lock, uint64_t deadline);
void wake_all(struct waitq *wq);
// Wakes t from whatever it sleeps on, or makes its next wait_on return at once (signals).
void thread_wake(struct thread *t);

// A lock that sleeps instead of spinning, for state guarded across disk I/O (filesystems).
// Not taken in IRQ handlers; not recursive.
struct mutex {
    spinlock_t lock;
    struct waitq wq;
    bool held;
};

#define MUTEX_INIT { SPINLOCK_INIT, WAITQ_INIT, false }

void mutex_lock(struct mutex *m);
void mutex_unlock(struct mutex *m);
