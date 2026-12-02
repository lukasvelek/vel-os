#include <stdint.h>
#include <stdbool.h>
#include "core/process.h"
#include "core/elf.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

// Far below USER_END on purpose: never map the top user page, so a user rip or rsp can
// never be close to the non-canonical hole.
#define USER_STACK_TOP 0x7fffffff0000ULL
#define USER_STACK_SIZE (16 * PAGE_SIZE)
#define USER_STACK_BOTTOM (USER_STACK_TOP - USER_STACK_SIZE)

// Guards the process list and tree and each process's zombie/status/thread fields.
// Lock order: process_lock before sched_lock (it wakes threads while held).
static spinlock_t process_lock = SPINLOCK_INIT;
static struct process *processes;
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

// Puts the System V start-up block on the stack page that ends at USER_STACK_TOP:
// argc, argv pointers, NULL, empty envp (NULL), empty auxv (AT_NULL), then the strings above.
// Returns the user rsp, 16-byte aligned and pointing at argc, as _start expects.
static uint64_t push_args(uint64_t top_page, char *const argv[], uint64_t argc)
{
    uint8_t *page = PHYS_TO_VIRT(top_page); // user address USER_STACK_TOP - PAGE_SIZE
    uint64_t base = USER_STACK_TOP - PAGE_SIZE;
    uint64_t sp = USER_STACK_TOP;
    uint64_t ptrs[ARGS_MAX];

    for (uint64_t i = 0; i < argc; i++)
    {
        size_t len = strlen(argv[i]) + 1;
        sp -= len;
        memcpy(page + (sp - base), argv[i], len);
        ptrs[i] = sp;
    }

    sp = ALIGN_DOWN(sp - (1 + argc + 1 + 1 + 2) * 8, 16);
    uint64_t *w = (uint64_t *)(page + (sp - base));
    *w++ = argc;
    for (uint64_t i = 0; i < argc; i++)
        *w++ = ptrs[i];
    *w++ = 0; // end of argv
    *w++ = 0; // end of envp
    *w++ = 0; // auxv: AT_NULL
    *w++ = 0;
    return sp;
}

// Builds a new address space running the ELF at path with argv (kernel memory).
// 0 and the address space + start registers, or -errno.
static int64_t load_program(const char *path, char *const argv[], uint64_t *pml4_out,
                            struct interrupt_frame *frame)
{
    uint64_t argc = 0, arg_bytes = 0;
    for (; argv != NULL && argv[argc] != NULL; argc++)
    {
        if (argc == ARGS_MAX)
            return -E2BIG;
        arg_bytes += strlen(argv[argc]) + 1;
    }
    if (arg_bytes > ARGS_MAX_BYTES)
        return -E2BIG;

    struct vnode *f = vfs_lookup(path);
    if (f == NULL)
        return -ENOENT;
    if (f->type != VFS_FILE || f->size == 0)
        return -ENOEXEC;

    // shortcut: reads the whole file into the heap first; map pages straight from the page cache once there is one
    void *image = kmalloc(f->size);
    if (image == NULL)
        return -ENOEXEC;

    uint64_t pml4 = vmm_new_address_space();
    uint64_t entry;
    bool ok = vfs_read(f, 0, image, f->size) == (int64_t)f->size
              && elf_load(pml4, image, f->size, USER_STACK_BOTTOM, &entry) == 0;
    kfree(image);

    if (!ok)
    {
        vmm_free_address_space(pml4);
        return -ENOEXEC;
    }

    // stack, read + write, not executable
    uint64_t top_page = 0;
    for (uint64_t va = USER_STACK_BOTTOM; va < USER_STACK_TOP; va += PAGE_SIZE)
    {
        top_page = pmm_alloc();
        vmm_map_in(pml4, va, top_page, PTE_USER | PTE_WRITE | PTE_NX);
    }

    *pml4_out = pml4;
    *frame = user_frame(entry, push_args(top_page, argv, argc));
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
    spin_unlock_irqrestore(&process_lock, flags);
}

// takes p off the process list; called with process_lock held
static void unlink_from_list(struct process *p)
{
    struct process **link = &processes;
    while (*link != p)
        link = &(*link)->next;
    *link = p->next;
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

    signal_deliver(); // it may have been killed before it ever ran
    enter_user_frame(&f);
}

int64_t process_spawn(const char *path, char *const argv[])
{
    uint64_t pml4;
    struct interrupt_frame frame;
    int64_t err = load_program(path, argv, &pml4, &frame);
    if (err < 0)
        return err;

    struct process *p = process_alloc(path);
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
    struct process *parent = current();
    struct process *child = process_alloc(parent->name);

    child->pgid = parent->pgid;
    child->ignored = parent->ignored;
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

    uint64_t pml4 = vmm_fork_address_space();
    process_link(child, parent);
    int64_t pid = child->pid; // child stays until we wait for it, but read it before it runs anyway
    thread_create(child->name, process_start, child, pml4);
    return pid;
}

int64_t process_execve(struct interrupt_frame *f, const char *path, char *const argv[])
{
    uint64_t pml4;
    struct interrupt_frame frame;
    int64_t err = load_program(path, argv, &pml4, &frame);
    if (err < 0)
        return err; // the old program carries on

    uint64_t old;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(old));
    thread_set_cr3(pml4);
    vmm_free_address_space(old);

    set_name(current(), path);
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
        return process_kill_group(-pid, sig);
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

int64_t process_signal(int sig, uint64_t setting)
{
    if (sig <= 0 || sig >= NSIG || sig == SIGKILL || setting > SIG_IGN)
        return -EINVAL;

    struct process *p = current();
    uint64_t bit = 1ULL << sig;
    int64_t old = (p->ignored & bit) ? SIG_IGN : SIG_DFL;

    if (setting == SIG_IGN)
        p->ignored |= bit;
    else
        p->ignored &= ~bit;
    return old;
}

// signals whose action is to end the process: all but the ignored ones and SIGCHLD
static uint64_t fatal_signals(struct process *p)
{
    return (~p->ignored & ~(1ULL << SIGCHLD)) | (1ULL << SIGKILL);
}

bool signal_pending(void)
{
    struct process *p = current();
    if (p == NULL)
        return false;
    return (__atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & fatal_signals(p)) != 0;
}

void signal_deliver(void)
{
    struct process *p = current();
    if (p == NULL)
        return;

    uint64_t pending = __atomic_load_n(&p->pending, __ATOMIC_ACQUIRE);
    uint64_t fatal = pending & fatal_signals(p);

    if (fatal != 0)
        process_exit(W_SIGNALED(__builtin_ctzll(fatal)));
    if (pending != 0)
        __atomic_fetch_and(&p->pending, ~pending, __ATOMIC_RELAXED); // the rest are ignored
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
