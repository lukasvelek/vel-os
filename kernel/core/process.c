#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "core/process.h"
#include "core/elf.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/fpu.h"
#include "arch/x86_64/gdt.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/uspace.h"
#include "mm/vmm.h"

#define USER_STACK_TOP  USER_LIMIT
#define USER_STACK_SIZE (8ULL << 20) // demand-zero: only the pages it touches use memory
#define PROCESS_MAX     256          // fork fails with EAGAIN beyond this

#define AT_NULL   0
#define AT_PAGESZ 6
#define AT_ENTRY  9
#define AT_RANDOM 25
#define AT_EXECFN 31

// Guards the process list and tree and each process's zombie/status/thread fields.
// Lock order: process_lock before sched_lock (it wakes threads while held).
static spinlock_t process_lock = SPINLOCK_INIT;
static struct process *processes;
static int process_count;
static int64_t next_pid = 1;
static struct process *init_process; // adopts orphans; the last process the kernel started

void enter_user_frame(struct interrupt_frame *f); // usermode.S

static struct process *current(void)
{
    return thread_current_process();
}

static struct interrupt_frame user_frame(uint64_t rip, uint64_t rsp)
{
    return (struct interrupt_frame){
        .rip = rip, .cs = GDT_USER_CODE | 3, .rflags = 0x202, // interrupts on
        .rsp = rsp, .ss = GDT_USER_DATA | 3,
    };
}

static void set_name(struct process *p, const char *path)
{
    size_t len = strlen(path) < sizeof(p->name) - 1 ? strlen(path) : sizeof(p->name) - 1;
    memcpy(p->name, path, len);
    p->name[len] = '\0';
}

// copies the strings of a NULL-terminated array to just below *sp (user address of the
// stack page at page); their user addresses go into ptrs
static void push_strings(uint8_t *page, uint64_t base, uint64_t *sp, char *const strs[], uint64_t n, uint64_t *ptrs)
{
    for (uint64_t i = 0; i < n; i++)
    {
        size_t len = strlen(strs[i]) + 1;
        *sp -= len;
        memcpy(page + (*sp - base), strs[i], len);
        ptrs[i] = *sp;
    }
}

// Puts the System V start-up block on the stack page that ends at USER_STACK_TOP:
// argc, argv pointers, NULL, envp pointers, NULL, auxv, then the strings above.
// Returns the user rsp, 16-byte aligned and pointing at argc, as _start expects.
static uint64_t push_args(uint64_t top_page, char *const argv[], uint64_t argc,
                          char *const envp[], uint64_t envc, uint64_t entry)
{
    uint8_t *page = PHYS_TO_VIRT(top_page); // user address USER_STACK_TOP - PAGE_SIZE
    uint64_t base = USER_STACK_TOP - PAGE_SIZE;
    uint64_t sp = USER_STACK_TOP;
    uint64_t argp[ARGS_MAX], envpp[ARGS_MAX];

    // 16 bytes for AT_RANDOM (stack protector canary). shortcut: the timestamp counter, not a real entropy source
    sp -= 16;
    for (int i = 0; i < 2; i++)
    {
        uint64_t lo, hi;
        __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
        uint64_t r = ((hi << 32) | lo) * 0x9E3779B97F4A7C15ULL;
        memcpy(page + (sp - base) + 8 * i, &r, 8);
    }
    uint64_t random = sp;

    push_strings(page, base, &sp, argv, argc, argp);
    push_strings(page, base, &sp, envp, envc, envpp);

    uint64_t auxv[] = { AT_PAGESZ, PAGE_SIZE, AT_ENTRY, entry, AT_RANDOM, random,
                        AT_EXECFN, argc > 0 ? argp[0] : 0, AT_NULL, 0 };
    uint64_t words = 1 + argc + 1 + envc + 1 + sizeof(auxv) / 8;
    sp = ALIGN_DOWN(sp - words * 8, 16);

    uint64_t *w = (uint64_t *)(page + (sp - base));
    *w++ = argc;
    for (uint64_t i = 0; i < argc; i++)
        *w++ = argp[i];
    *w++ = 0;
    for (uint64_t i = 0; i < envc; i++)
        *w++ = envpp[i];
    *w++ = 0;
    memcpy(w, auxv, sizeof(auxv));
    return sp;
}

// counts a NULL-terminated array, adding the string sizes to *bytes; -E2BIG if too long
static int64_t count_strings(char *const strs[], uint64_t *bytes)
{
    uint64_t n = 0;
    for (; strs != NULL && strs[n] != NULL; n++)
    {
        if (n == ARGS_MAX)
            return -E2BIG;
        *bytes += strlen(strs[n]) + 1;
    }
    return (int64_t)n;
}

// Builds a new address space and memory map running the ELF at path with argv and envp
// (kernel memory). 0 and the address space + start registers, or -errno.
static int64_t load_program(const char *path, char *const argv[], char *const envp[],
                            uint64_t *pml4_out, struct interrupt_frame *frame, struct uspace *mem)
{
    uint64_t bytes = 0;
    int64_t argc = count_strings(argv, &bytes);
    int64_t envc = count_strings(envp, &bytes);
    if (argc < 0 || envc < 0 || bytes > ARGS_MAX_BYTES)
        return -E2BIG;

    struct vnode *f = vfs_lookup(path);
    if (f == NULL)
        return -ENOENT;
    if (f->type != VFS_FILE || f->size == 0)
        return -ENOEXEC;

    // initrd files are used in place; others are read into the heap first.
    // shortcut: the heap copy is the whole file; map pages from the page cache once there is one
    const void *image = f->ops->data != NULL ? f->ops->data(f) : NULL;
    void *copy = NULL;
    if (image == NULL)
    {
        if ((copy = kmalloc(f->size)) == NULL || vfs_read(f, 0, copy, f->size) != (int64_t)f->size)
        {
            kfree(copy);
            return -ENOEXEC;
        }
        image = copy;
    }

    *mem = (struct uspace){ 0 };
    uint64_t pml4 = vmm_new_address_space();
    uint64_t entry, end;
    int64_t err = elf_load(pml4, image, f->size, USER_PROGRAM_LIMIT, mem, &entry, &end);
    kfree(copy);

    // the stack: an area that fills in as it's used, with the top page there from the start
    uint64_t top_page = 0;
    if (err == 0)
        err = uspace_add(mem, USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP, PROT_READ | PROT_WRITE);
    if (err == 0 && (top_page = pmm_alloc_user()) == 0)
        err = -ENOMEM;
    if (err < 0)
    {
        vmm_free_address_space(pml4);
        uspace_free(mem);
        return err;
    }
    vmm_map_in(pml4, USER_STACK_TOP - PAGE_SIZE, top_page, PTE_USER | PTE_WRITE | PTE_NX);

    mem->brk_start = mem->brk = end;
    *pml4_out = pml4;
    *frame = user_frame(entry, push_args(top_page, argv, argc, envp, envc, entry));
    return 0;
}

static struct process *process_alloc(const char *name)
{
    struct process *p = kmalloc(sizeof(*p));
    *p = (struct process){ .child_exited = WAITQ_INIT };
    set_name(p, name);
    return p;
}

// gives p a pid and makes it visible: in the process list and its parent's children
static void process_link(struct process *p, struct process *parent)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    p->pid = next_pid++;
    if (p->pgid == 0)
        p->pgid = p->pid;
    p->parent = parent;
    if (parent != NULL)
    {
        p->sibling = parent->children;
        parent->children = p;
    }
    p->next = processes;
    processes = p;
    process_count++;
    spin_unlock_irqrestore(&process_lock, flags);
}

// takes p off the process list; called with process_lock held
static void unlink_from_list(struct process *p)
{
    struct process **link = &processes;
    while (*link != p)
        link = &(*link)->next;
    *link = p->next;
    process_count--;
}

// first code of every process thread: runs in the kernel, then drops to ring 3
static void process_start(void *arg)
{
    struct process *p = arg;
    thread_set_process(p);

    uint64_t flags = spin_lock_irqsave(&process_lock);
    p->thread = thread_current(); // from now on signals can wake it
    spin_unlock_irqrestore(&process_lock, flags);

    struct interrupt_frame f = *p->start_frame;
    kfree(p->start_frame);
    p->start_frame = NULL;

    // our live registers become the thread's: the scheduler saves them from here on
    if (p->start_fpu != NULL)
    {
        fpu_restore(p->start_fpu);
        kfree(p->start_fpu);
        p->start_fpu = NULL;
    }
    else
    {
        fpu_restore(&fpu_default);
    }
    thread_set_fs_base(p->start_fs_base);

    signal_deliver(&f); // it may have been killed before it ever ran
    enter_user_frame(&f);
}

int64_t process_spawn(const char *path, char *const argv[])
{
    uint64_t pml4;
    struct interrupt_frame frame;
    struct uspace mem;
    char *no_env[] = { NULL };
    int64_t err = load_program(path, argv, no_env, &pml4, &frame, &mem);
    if (err < 0)
        return err;

    struct process *p = process_alloc(path);
    p->mem = mem;
    p->start_frame = kmalloc(sizeof(frame));
    *p->start_frame = frame;
    p->fds[0] = console_open();
    for (int fd = 1; fd <= 2; fd++)
    {
        file_ref(p->fds[0]);
        p->fds[fd] = p->fds[0];
    }

    process_link(p, NULL);
    int64_t pid = p->pid;
    init_process = p;
    thread_create(p->name, process_start, p, pml4);
    return pid;
}

int process_wait(int64_t pid)
{
    for (;;)
    {
        uint64_t flags = spin_lock_irqsave(&process_lock);
        struct process *p = processes;
        while (p != NULL && !(p->pid == pid && p->parent == NULL))
            p = p->next;

        if (p == NULL)
        {
            spin_unlock_irqrestore(&process_lock, flags);
            return -ECHILD;
        }
        if (p->zombie)
        {
            int status = p->status;
            unlink_from_list(p);
            if (init_process == p)
                init_process = NULL;
            spin_unlock_irqrestore(&process_lock, flags);
            kfree(p);
            return status;
        }

        spin_unlock_irqrestore(&process_lock, flags);
        wait_for_interrupt(); // shortcut: polls each tick; only kmain waits this way, for init
    }
}

int64_t process_fork(struct interrupt_frame *f)
{
    if (__atomic_load_n(&process_count, __ATOMIC_RELAXED) >= PROCESS_MAX)
        return -EAGAIN;

    uint64_t pml4 = vmm_fork_address_space();
    if (pml4 == 0)
        return -ENOMEM;

    struct process *parent = current();
    struct process *child = process_alloc(parent->name);

    child->pgid = parent->pgid;
    memcpy(child->actions, parent->actions, sizeof(child->actions));
    child->blocked = parent->blocked;
    uspace_copy(&child->mem, &parent->mem);
    for (int fd = 0; fd < FD_MAX; fd++)
    {
        if (parent->fds[fd] != NULL)
        {
            file_ref(parent->fds[fd]);
            child->fds[fd] = parent->fds[fd];
        }
    }

    child->start_frame = kmalloc(sizeof(*f));
    *child->start_frame = *f;
    child->start_frame->rax = 0; // fork returns 0 in the child
    child->start_fpu = kmalloc(sizeof(struct fpu_state)); // kmalloc gives 16-byte alignment
    fpu_save(child->start_fpu);
    child->start_fs_base = thread_fs_base();

    process_link(child, parent);
    int64_t pid = child->pid; // child stays until we wait for it, but read it before it runs anyway
    thread_create(child->name, process_start, child, pml4);
    return pid;
}

int64_t process_execve(struct interrupt_frame *f, const char *path, char *const argv[], char *const envp[])
{
    uint64_t pml4;
    struct interrupt_frame frame;
    struct uspace mem;
    int64_t err = load_program(path, argv, envp, &pml4, &frame, &mem);
    if (err < 0)
        return err; // the old program carries on

    uint64_t old;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(old));
    thread_set_cr3(pml4);
    vmm_free_address_space(old);

    struct process *p = current();
    uspace_free(&p->mem);
    p->mem = mem;
    for (int sig = 0; sig < NSIG; sig++) // handlers are gone with the old program; ignoring stays
        if (p->actions[sig].handler != SIG_IGN)
            p->actions[sig] = (struct sys_sigaction){ .handler = SIG_DFL };
    fpu_restore(&fpu_default);
    thread_set_fs_base(0);

    set_name(p, path);
    *f = frame; // syscall_entry returns into the new program
    return 0;
}

// does child c match waitpid's pid argument, for caller me?
static bool wait_matches(struct process *c, int64_t pid, struct process *me)
{
    if (pid > 0)
        return c->pid == pid;
    if (pid == -1)
        return true;
    return c->pgid == (pid == 0 ? me->pgid : -pid);
}

int64_t process_waitpid(int64_t pid, int *status, int options)
{
    struct process *me = current();
    uint64_t flags = spin_lock_irqsave(&process_lock);

    for (;;)
    {
        bool any = false;

        for (struct process **link = &me->children; *link != NULL; link = &(*link)->sibling)
        {
            struct process *c = *link;
            if (!wait_matches(c, pid, me))
                continue;
            any = true;
            if (!c->zombie)
                continue;

            *link = c->sibling;
            unlink_from_list(c);
            spin_unlock_irqrestore(&process_lock, flags);

            int64_t child_pid = c->pid;
            *status = c->status;
            kfree(c);
            return child_pid;
        }

        if (!any)
        {
            spin_unlock_irqrestore(&process_lock, flags);
            return -ECHILD;
        }
        if (options & WNOHANG)
        {
            spin_unlock_irqrestore(&process_lock, flags);
            return 0;
        }
        if (signal_pending())
        {
            spin_unlock_irqrestore(&process_lock, flags);
            return -EINTR;
        }
        wait_on(&me->child_exited, &process_lock);
    }
}

// called with process_lock held
static void send_signal(struct process *p, int sig)
{
    if (p->zombie || sig == 0)
        return;
    __atomic_fetch_or(&p->pending, 1ULL << sig, __ATOMIC_RELEASE);
    if (p->thread != NULL)
        thread_wake(p->thread); // out of a blocking call, so it can act on it
}

void process_exit(int status)
{
    struct process *p = current();

    for (int fd = 0; fd < FD_MAX; fd++)
    {
        if (p->fds[fd] != NULL)
        {
            file_unref(p->fds[fd]);
            p->fds[fd] = NULL;
        }
    }
    // free the pages now, not when the thread is reaped: the parent may need them as soon as it wakes.
    // The page tables go with the address space.
    vmm_user_unmap(0, USER_LIMIT);
    uspace_free(&p->mem);

    spin_lock_irqsave(&process_lock); // interrupts stay off until this thread is gone

    // init adopts the children; it collects their status when they exit
    struct process *heir = init_process != p ? init_process : NULL;
    while (p->children != NULL)
    {
        struct process *c = p->children;
        p->children = c->sibling;
        c->parent = heir;
        c->sibling = NULL;
        if (heir != NULL)
        {
            c->sibling = heir->children;
            heir->children = c;
            if (c->zombie)
                wake_all(&heir->child_exited);
        }
    }

    p->zombie = true;
    p->status = status;
    if (p->parent != NULL)
    {
        send_signal(p->parent, SIGCHLD);
        wake_all(&p->parent->child_exited);
    }

    // From here the parent may free p. thread_exit only reads the thread, whose name points
    // into p, in a panic message that can't happen.
    spin_unlock(&process_lock);
    thread_exit();
}

int64_t process_kill_group(int64_t pgid, int sig)
{
    if (sig < 0 || sig >= NSIG || pgid <= 0)
        return -EINVAL;

    bool found = false;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL; p = p->next)
    {
        if (p->pgid == pgid && !p->zombie)
        {
            send_signal(p, sig);
            found = true;
        }
    }
    spin_unlock_irqrestore(&process_lock, flags);

    return found ? 0 : -ESRCH;
}

int64_t process_kill(int64_t pid, int sig)
{
    if (pid == 0)
        return process_kill_group(current()->pgid, sig);
    if (pid == -1)
        return -EINVAL; // shortcut: "every process" not supported; add with users and permissions (M20)
    if (pid < 0)
        return pid == INT64_MIN ? -ESRCH : process_kill_group(-pid, sig);
    if (sig < 0 || sig >= NSIG)
        return -EINVAL;

    int64_t err = -ESRCH;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL; p = p->next)
    {
        if (p->pid == pid && !p->zombie)
        {
            send_signal(p, sig);
            err = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return err;
}

int64_t process_getppid(void)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct process *parent = current()->parent;
    int64_t pid = parent != NULL ? parent->pid : 0;
    spin_unlock_irqrestore(&process_lock, flags);
    return pid;
}

// ---- signals ----

#define UNBLOCKABLE ((1ULL << SIGKILL) | (1ULL << SIGSTOP))
#define SIG_VALID   (~1ULL) // signals 1-63

// What a handler finds on its stack. rsp points at restorer when the handler starts, as
// if called from there; rsp % 16 == 8, so fpu is 16-byte aligned.
struct signal_frame {
    uint64_t restorer;
    struct sys_siginfo info;
    struct interrupt_frame regs; // what to go back to
    uint64_t blocked;            // the mask before the handler
    uint64_t pad;
    uint8_t fpu[FPU_STATE_SIZE];
};
_Static_assert(offsetof(struct signal_frame, fpu) % 16 == 8, "fpu must be 16-byte aligned when the frame starts at 8 mod 16");

int64_t process_sigaction(int sig, const struct sys_sigaction *act, struct sys_sigaction *old)
{
    if (sig <= 0 || sig >= NSIG || ((1ULL << sig) & UNBLOCKABLE && act != NULL))
        return -EINVAL;

    struct process *p = current();
    if (old != NULL)
        *old = p->actions[sig];
    if (act != NULL)
    {
        if (act->handler > SIG_IGN && !(act->flags & SA_RESTORER))
            return -EINVAL; // nowhere for the handler to return to
        p->actions[sig] = *act;
        p->actions[sig].mask &= SIG_VALID & ~UNBLOCKABLE;
    }
    return 0;
}

int64_t process_sigprocmask(int how, const uint64_t *set, uint64_t *old)
{
    struct process *p = current();
    if (old != NULL)
        *old = p->blocked;
    if (set == NULL)
        return 0;

    uint64_t s = *set & SIG_VALID & ~UNBLOCKABLE;
    switch (how)
    {
        case SIG_BLOCK:   p->blocked |= s; break;
        case SIG_UNBLOCK: p->blocked &= ~s; break;
        case SIG_SETMASK: p->blocked = s; break;
        default:          return -EINVAL;
    }
    return 0;
}

static bool ignores(struct process *p, int sig)
{
    uint64_t h = p->actions[sig].handler;
    return h == SIG_IGN || (h == SIG_DFL && sig == SIGCHLD);
}

// pending signals that are not blocked or ignored
static uint64_t actionable(struct process *p)
{
    uint64_t pending = __atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & ~p->blocked;
    for (uint64_t bits = pending; bits != 0; bits &= bits - 1)
    {
        int sig = __builtin_ctzll(bits);
        if (ignores(p, sig))
            pending &= ~(1ULL << sig);
    }
    return pending;
}

bool signal_pending(void)
{
    struct process *p = current();
    return p != NULL && actionable(p) != 0;
}

// Points f at the handler for sig, with a signal_frame below the user stack. False if the
// stack can't take it.
static bool push_signal_frame(struct process *p, struct interrupt_frame *f, int sig)
{
    struct sys_sigaction *a = &p->actions[sig];
    uint64_t sp = ALIGN_DOWN(f->rsp - 128 - sizeof(struct signal_frame), 16) - 8; // past the red zone
    if (f->rsp < 4096 || !user_writable(sp, sizeof(struct signal_frame)))
        return false;

    struct signal_frame *frame = (struct signal_frame *)sp;
    frame->restorer = a->restorer;
    frame->info = (struct sys_siginfo){ .signo = sig };
    frame->regs = *f;
    frame->blocked = p->blocked;
    fpu_save((struct fpu_state *)frame->fpu);

    f->rip = a->handler;
    f->rsp = sp;
    f->rdi = sig;
    f->rsi = (uint64_t)&frame->info;
    f->rdx = 0; // shortcut: no ucontext_t for SA_SIGINFO handlers; add one when a program needs it
    f->rax = 0;
    f->rflags &= ~(1ULL << 10); // the ABI wants the direction flag clear
    fpu_restore(&fpu_default);

    p->blocked |= a->mask;
    if (!(a->flags & SA_NODEFER))
        p->blocked |= 1ULL << sig;
    if (a->flags & SA_RESETHAND)
        *a = (struct sys_sigaction){ .handler = SIG_DFL };
    return true;
}

void signal_deliver(struct interrupt_frame *f)
{
    struct process *p = current();
    if (p == NULL)
        return;

    // ignored signals are dropped; blocked ones wait
    uint64_t pending = __atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & ~p->blocked;
    uint64_t act = actionable(p);
    if (pending & ~act)
        __atomic_fetch_and(&p->pending, ~(pending & ~act), __ATOMIC_RELAXED);
    if (act == 0)
        return;

    if (act & (1ULL << SIGKILL))
        process_exit(W_SIGNALED(SIGKILL));

    int sig = __builtin_ctzll(act);
    __atomic_fetch_and(&p->pending, ~(1ULL << sig), __ATOMIC_RELAXED);
    if (p->actions[sig].handler == SIG_DFL)
        process_exit(W_SIGNALED(sig)); // shortcut: every default action that isn't "ignore" ends the process (no stop/continue)
    if (!push_signal_frame(p, f, sig))
        process_exit(W_SIGNALED(SIGSEGV));
    // one handler at a time: the next pending one is delivered when this one returns (sigreturn)
}

void process_sigreturn(struct interrupt_frame *f)
{
    struct process *p = current();
    uint64_t addr = f->rsp - 8; // the handler's ret popped the restorer address
    if (!user_readable(addr, sizeof(struct signal_frame)))
        process_exit(W_SIGNALED(SIGSEGV));

    const struct signal_frame *frame = (const struct signal_frame *)addr;
    struct interrupt_frame regs = frame->regs;
    struct fpu_state fpu;
    memcpy(&fpu, frame->fpu, sizeof(fpu));

    // the frame is user memory: never let it give the process kernel privileges or make iretq fault
    if (regs.rip >= USER_LIMIT || regs.rsp >= USER_LIMIT)
        process_exit(W_SIGNALED(SIGSEGV));
    regs.cs = GDT_USER_CODE | 3;
    regs.ss = GDT_USER_DATA | 3;
    regs.rflags = (regs.rflags & 0x40DD5) | 0x202; // arithmetic flags, TF, DF, AC; IF on, IOPL 0
    fpu_sanitize(&fpu);

    *f = regs;
    fpu_restore(&fpu);
    p->blocked = frame->blocked & SIG_VALID & ~UNBLOCKABLE;
}

int64_t process_setpgid(int64_t pid, int64_t pgid)
{
    struct process *me = current();
    int64_t err = -ESRCH;

    if (pgid < 0)
        return -EINVAL;

    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct process *target = NULL;
    if (pid == 0 || pid == me->pid)
        target = me;
    for (struct process *c = me->children; target == NULL && c != NULL; c = c->sibling)
        if (c->pid == pid)
            target = c;

    if (target != NULL)
    {
        target->pgid = pgid != 0 ? pgid : target->pid;
        err = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return err;
}

int64_t process_getpgid(int64_t pid)
{
    if (pid == 0)
        return current()->pgid;

    int64_t result = -ESRCH;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL; p = p->next)
    {
        if (p->pid == pid)
        {
            result = p->pgid;
            break;
        }
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}
