#include <stdint.h>
#include <stdbool.h>
#include "core/process.h"
#include "core/elf.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

// Far below USER_END on purpose: never map the top user page, because a syscall
// returning to a non-canonical address there would fault in kernel mode (sysret erratum).
#define USER_STACK_TOP 0x7fffffff0000ULL
#define USER_STACK_SIZE (16 * PAGE_SIZE)
#define USER_STACK_BOTTOM (USER_STACK_TOP - USER_STACK_SIZE)

struct process {
    int64_t pid;
    char name[64];          // the thread's name points here
    uint64_t entry, rsp;    // where user mode starts
    bool exited;            // set last, with __atomic: the waiter may free the process right after
    int64_t exit_code;
    struct process *next;   // in the list of processes nobody waits for yet
};

// shortcut: no parent/child links, anyone may wait for any pid, and a process nobody waits
// for is never freed; replace with real parents and zombies in M11 (waitpid, SIGCHLD)
static spinlock_t process_lock = SPINLOCK_INIT;
static struct process *processes;
static int64_t next_pid = 1;

void jump_to_user(uint64_t rip, uint64_t rsp); // usermode.S

// first code of every process thread: runs in the kernel, then drops to ring 3
static void enter_user(void *arg)
{
    struct process *p = arg;
    thread_set_process(p);
    jump_to_user(p->entry, p->rsp);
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

int64_t process_spawn(const char *path, char *const argv[])
{
    uint64_t argc = 0, arg_bytes = 0;
    for (; argv != NULL && argv[argc] != NULL; argc++)
    {
        if (argc == ARGS_MAX)
            return -1;
        arg_bytes += strlen(argv[argc]) + 1;
    }
    if (arg_bytes > ARGS_MAX_BYTES)
        return -1;

    struct vnode *f = vfs_lookup(path);
    if (f == NULL || f->type != VFS_FILE || f->size == 0)
        return -1;

    // shortcut: reads the whole file into the heap first; map pages straight from the page cache once there is one
    void *image = kmalloc(f->size);
    if (image == NULL)
        return -1;

    uint64_t pml4 = vmm_new_address_space();
    uint64_t entry;
    bool ok = vfs_read(f, 0, image, f->size) == (int64_t)f->size
              && elf_load(pml4, image, f->size, USER_STACK_BOTTOM, &entry) == 0;
    kfree(image);

    if (!ok)
    {
        vmm_free_address_space(pml4);
        return -1;
    }

    // stack, read + write, not executable
    uint64_t top_page = 0;
    for (uint64_t va = USER_STACK_BOTTOM; va < USER_STACK_TOP; va += PAGE_SIZE)
    {
        top_page = pmm_alloc();
        vmm_map_in(pml4, va, top_page, PTE_USER | PTE_WRITE | PTE_NX);
    }

    struct process *p = kmalloc(sizeof(*p));
    size_t name_len = strlen(path) < sizeof(p->name) - 1 ? strlen(path) : sizeof(p->name) - 1;
    memcpy(p->name, path, name_len);
    p->name[name_len] = '\0';
    p->entry = entry;
    p->rsp = push_args(top_page, argv, argc);
    p->exited = false;
    p->exit_code = 0;

    uint64_t flags = spin_lock_irqsave(&process_lock);
    p->pid = next_pid++;
    p->next = processes;
    processes = p;
    spin_unlock_irqrestore(&process_lock, flags);

    int64_t pid = p->pid; // p may be gone once the thread runs: something could wait for it
    thread_create(p->name, enter_user, p, pml4);
    return pid;
}

int64_t process_wait(int64_t pid)
{
    // take it off the list first, so a second waiter can't free it too
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct process **link = &processes;
    while (*link != NULL && (*link)->pid != pid)
        link = &(*link)->next;
    struct process *p = *link;
    if (p == thread_current_process())
        p = NULL; // waiting for itself would never end
    if (p != NULL)
        *link = p->next;
    spin_unlock_irqrestore(&process_lock, flags);

    if (p == NULL)
        return -1;

    // shortcut: polls once per tick instead of sleeping on a wait queue; add wait queues in M11
    while (!__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
        wait_for_interrupt();

    int64_t code = p->exit_code;
    kfree(p);
    return code;
}

void process_exit(int64_t code)
{
    struct process *p = thread_current_process();

    cli(); // nothing may run on this cpu between exited and the thread being gone
    p->exit_code = code;
    // From here the waiter may free p. thread_exit only reads the thread, whose name points
    // into p, in its panic message, which can't happen.
    __atomic_store_n(&p->exited, true, __ATOMIC_RELEASE);
    thread_exit();
}
