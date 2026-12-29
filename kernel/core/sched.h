#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#ifdef __x86_64__
#include "arch/gdt.h"
#endif
#include "core/spinlock.h"

struct thread;
struct process;
struct interrupt_frame;
struct fpu_state;
struct sys_siginfo;

void sched_init(void); // turns the running code (kmain) into the first thread
void sched_init_ap(void); // on another cpu: turns the running code into its idle thread
__attribute__((noreturn)) void sched_idle(void); // what an idle thread runs
// cr3 = address space to run in (0 = kernel only).
struct thread *thread_create(const char *name, void (*entry)(void *), void *arg, uint64_t cr3);

struct waitq { // see "Wait queues" below
    struct thread *head; // guarded by waitq_lock (sched.c)
};

// What a thread of a user process has of its own (M26b); process.c owns it, under process_lock
// unless it says otherwise.
struct thread_user {
    int64_t tid;            // the main thread's is the pid
    uint64_t blocked;       // bit n: signal n waits; only the thread itself touches it
    uint64_t sigwait;       // signals its sigwait waits for, blocked or not; under process_lock
    uint64_t pending;       // bit n: signal n sent to this thread (tgkill); changed with __atomic
    int64_t trace_nr;       // any call that just returned to signal_deliver, or -1: made again if only a tracer's stop cut it short
    int64_t restart_nr;     // a restartable call that just failed with EINTR (SA_RESTART runs it again), or -1
    bool restart_always;    // a call that failed with EINTR is made again whatever the handler's flags, or with none run (FUTEX_LOCK_PI)
    struct thread *next;    // in its process's list of threads
    int64_t orig_rax;       // the system call it is in, or -1 (ptrace's orig_rax: a tracer may change it at entry)
    // M65: user memory its system call uses (uspace.c's pin), which stays out of swap
    #define THREAD_PINS 8
    struct { uint64_t start, end; } pins[THREAD_PINS];
    uint32_t npins;         // THREAD_PINS + 1: more than fit
    // Linux programs (M50a):
    int64_t at_fd[2];       // the directory descriptors of the call's paths (openat), or AT_FDCWD
    uint64_t clear_tid;     // CLONE_CHILD_CLEARTID: this word becomes 0, with a futex wake, when the thread ends
    uint64_t alt_sp, alt_size; // sigaltstack, for handlers with SA_ONSTACK; size 0: none
    bool mask_saved;        // the call runs with a signal mask of its own; the one to go back to is saved_mask
    uint64_t saved_mask;
    // ptrace (M62):
    struct process *tracer; // who traces it, or NULL; the rest matters only then
    uint32_t trace_opts;    // PTRACE_O_*
    bool trace_seized;      // PTRACE_SEIZE: no SIGSTOP at attach, PTRACE_INTERRUPT allowed
    bool trace_syscalls;    // stop at the next system call's entry or exit
    bool trace_interrupt;   // PTRACE_INTERRUPT: stop as soon as it can
    bool stepping;          // resumed by PTRACE_SINGLESTEP
    const struct sys_siginfo *fault_info; // what signal_fault tells the handler, if more than an address (seccomp's SIGSYS)
    bool trace_stopped;     // waiting for the tracer, with what follows valid
    bool trace_reported;    // the tracer's waitpid has seen this stop
    int trace_status;       // wait status of the stop
    int trace_sig;          // the signal the tracer resumed it with
    uint64_t trace_msg;     // PTRACE_GETEVENTMSG
    uint64_t trace_fs_base;
    struct interrupt_frame *trace_frame;
    struct fpu_state *trace_fpu;
    struct sys_siginfo *trace_info;
    struct waitq trace_wait;
};
bool thread_asleep(const struct thread *t); // in a wait queue, as of now (/proc/TID/stat)
struct thread_user *thread_user(struct thread *t);
struct thread *thread_current(void);
const char *thread_current_name(void);
void thread_set_process(struct process *p); // marks the current thread as running p
uint32_t sched_cpus(void); // how many cpus run threads
uint32_t process_uid(struct process *p); // process.c: who its cpu time counts for
struct process *thread_current_process(void); // NULL in kernel threads
void thread_set_cr3(uint64_t cr3); // switches the current thread to another address space
// The segment registers of a 32-bit program's thread (M50b), and the descriptors its TLS lives in. 64-bit programs have
// none of it (compat false): theirs are null.
struct thread_segs {
    bool compat;
#ifdef __x86_64__
    uint16_t ds, es, fs, gs;
    uint64_t tls[GDT_TLS_COUNT];
#endif
};
struct thread_segs thread_get_segs(void);          // the current thread's
void thread_set_segs(const struct thread_segs *s); // of the current thread, at once
void thread_set_fs_base(uint64_t base); // the current thread's user TLS pointer
uint64_t thread_fs_base(void);
void thread_yield(void);
__attribute__((noreturn)) void thread_exit(void);
void schedule(void); // switch to the next thread; call with interrupts disabled
// The timer interrupt (interrupts off): wakes wait_on_until sleepers whose deadline is <= now.
void sched_wake_expired(uint64_t now);
int *thread_errno(void); // the current thread's errno, for vendored code that sets one (lwIP's sockets)
bool sched_is_stack_guard(uint64_t addr); // addr is in the guard page below a kernel thread stack
struct process;
void process_charge(struct process *p, uint64_t ns); // process.c: a thread of p was on a cpu that long
uint64_t sched_running_ns(void); // how long the calling thread has been on its cpu, not charged yet
size_t sched_format_stat(char *buf, size_t size); // /proc/stat: each cpu's busy and idle time, as Linux writes it
void sched_reap_all(void);                // frees ended threads now, not at each cpu's next switch: for counting memory
uint64_t sched_stack_pages(void);         // pages kernel stacks hold, in use or kept for reuse

// Wait queues. A thread sleeps in one until it is woken; it then re-checks what it waits for.

#define WAITQ_INIT { NULL }

// Sleeps on wq. Call with lock held (taken with spin_lock_irqsave) after finding that the
// condition isn't met yet; lock is released while asleep and held again on return.
// May return early (thread_wake), so always call it in a loop.
void wait_on(struct waitq *wq, spinlock_t *lock);
// wait_on that also returns once timer_ns() reaches deadline (a one-shot timer: within microseconds)
void wait_on_until(struct waitq *wq, spinlock_t *lock, uint64_t deadline);
void wake_all(struct waitq *wq);
// For a queue shared by several things to wait for: wake_key wakes the threads that wait for this one.
void wait_on_key(struct waitq *wq, spinlock_t *lock, uint64_t deadline, uint64_t key);
void wake_key(struct waitq *wq, uint64_t key);
// Wakes t from whatever it sleeps on, or makes its next wait_on return at once (signals).
void thread_wake(struct thread *t);

// A lock that sleeps instead of spinning, for state guarded across disk I/O (filesystems).
// Not taken in IRQ handlers; not recursive. While the holder is on a cpu, a waiter spins a little first: most holds are
// shorter than going to sleep and being woken.
struct mutex {
    spinlock_t lock;
    struct waitq wq;
    bool held;
    struct thread *owner; // the holder
};

#define MUTEX_INIT { SPINLOCK_INIT, WAITQ_INIT, false, NULL }

void mutex_lock(struct mutex *m);
void mutex_unlock(struct mutex *m);
