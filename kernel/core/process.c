#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "core/process.h"
#include "core/group.h"
#include "core/syscall_impl.h"
#include "drivers/timer.h"
#include "drivers/tty.h"
#include "core/elf.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "arch/cpu.h"
#include "arch/fpu.h"
#include "arch/frame.h"
#include "fs/file.h"
#include "fs/pcache.h"
#include "fs/vfs.h"
#include "fs/rlock.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/uspace.h"
#include "mm/vmm.h"
#include "mm/swap.h"

// ptrace's numbers, Linux's (mlibc's <sys/ptrace.h>)
#define PTRACE_TRACEME     0
#define PTRACE_PEEKTEXT    1
#define PTRACE_PEEKDATA    2
#define PTRACE_PEEKUSER    3
#define PTRACE_POKETEXT    4
#define PTRACE_POKEDATA    5
#define PTRACE_POKEUSER    6
#define PTRACE_CONT        7
#define PTRACE_KILL        8
#define PTRACE_SINGLESTEP  9
#define PTRACE_GETREGS     12
#define PTRACE_SETREGS     13
#define PTRACE_GETFPREGS   14
#define PTRACE_SETFPREGS   15
#define PTRACE_ATTACH      16
#define PTRACE_DETACH      17
#define PTRACE_SYSCALL     24
#define PTRACE_SETOPTIONS  0x4200
#define PTRACE_GETEVENTMSG 0x4201
#define PTRACE_GETSIGINFO  0x4202
#define PTRACE_SETSIGINFO  0x4203
#define PTRACE_GETREGSET   0x4204
#define PTRACE_SETREGSET   0x4205
#define PTRACE_SEIZE       0x4206
#define PTRACE_INTERRUPT   0x4207
#define PTRACE_O_TRACESYSGOOD 0x01
#define PTRACE_O_TRACEFORK    0x02
#define PTRACE_O_TRACECLONE   0x08
#define PTRACE_O_TRACEEXEC    0x10
#define PTRACE_O_TRACEEXIT    0x40
#define PTRACE_O_EXITKILL     0x100000
#define PTRACE_O_SUPPORTED    0x10007F // with TRACEVFORK and TRACEVFORKDONE, which never happen: there is only fork
#define PTRACE_EVENT_FORK  1
#define PTRACE_EVENT_CLONE 3
#define PTRACE_EVENT_EXEC  4
#define PTRACE_EVENT_EXIT  6
#define PTRACE_EVENT_STOP  128
#define NT_PRSTATUS 1
#define NT_PRFPREG  2
#define USER_AREA_SIZE 912          // Linux's struct user

#define USER_STACK_SIZE (8ULL << 20) // demand-zero: only the pages it touches use memory
#define PROCESS_MAX     256          // fork fails with EAGAIN beyond this

#define PIE_BASE        0x400000ULL  // a PIE program loads up to 256 MiB above this (ASLR)

#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_PAGESZ 6
#define AT_BASE   7
#define AT_ENTRY  9
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_EXECFN 31

// Guards the process list and tree and each process's zombie/status/thread fields.
// Lock order: process_lock before the scheduler's locks (it wakes threads while held).
static spinlock_t process_lock = SPINLOCK_INIT;
static struct process *processes;
static int process_count;
static int64_t next_pid = 1;
static struct process *init_process; // adopts orphans; the last process the kernel started

void enter_user_frame(struct interrupt_frame *f); // usermode.S
static bool zap_others(struct process *p);
static bool zapped(struct process *p);
static bool visible(const struct process *p);
static void pay_group(struct process *p);
static void send_signal(struct process *p, int sig);
struct trace_exit { int64_t tid; struct trace_exit *next; };
static void trace_restart(struct interrupt_frame *f);
static int trace_stop(struct interrupt_frame *f, int status, int sig, int code, uint64_t addr, uint64_t msg);
static void trace_drop_all(struct process *tracer);
static void drop_ctty(struct process *p);
static void drop_timers(struct process *p, bool all);
static __attribute__((noreturn)) void thread_leave(struct process *p);

static struct process *current(void)
{
    return thread_current_process();
}

static struct thread_user *me(void)
{
    return thread_user(thread_current());
}

static void set_name(struct process *p, const char *path)
{
    size_t len = strlen(path) < sizeof(p->name) - 1 ? strlen(path) : sizeof(p->name) - 1;
    memcpy(p->name, path, len);
    p->name[len] = '\0';
}

// copies the strings of a NULL-terminated array to just below *sp (user address of the
// start-up block at blk, which begins at user address base); their user addresses go into ptrs
static void push_strings(uint8_t *blk, uint64_t base, uint64_t *sp, char *const strs[], uint64_t n, uint64_t *ptrs)
{
    for (uint64_t i = 0; i < n; i++)
    {
        size_t len = strlen(strs[i]) + 1;
        *sp -= len;
        memcpy(blk + (*sp - base), strs[i], len);
        ptrs[i] = *sp;
    }
}

// Puts the System V start-up block at the top of the stack that ends at top, in fresh pages
// mapped into pml4: argc, argv pointers, NULL, envp pointers, NULL, auxv (aux_words of aux, then
// our own), then the strings above (bytes of them, path's included: AT_EXECFN). 0 with *rsp, the
// user rsp: 16-byte aligned and pointing at argc, as _start expects. -ENOMEM.
static int64_t push_args(uint64_t pml4, uint64_t top, const char *path, char *const argv[], uint64_t argc, char *const envp[],
                         uint64_t envc, uint64_t bytes, const uint64_t *aux, uint64_t aux_words, bool compat, uint64_t *rsp)
{
    const uint64_t word = compat ? 4 : 8;
    uint64_t auxv[] = { AT_PAGESZ, PAGE_SIZE, AT_RANDOM, 0, AT_EXECFN, 0, AT_NULL, 0 };
    uint64_t words = 1 + argc + 1 + envc + 1 + aux_words + sizeof(auxv) / 8;
    uint64_t size = ALIGN_UP(16 + bytes + words * word + 16, PAGE_SIZE); // + the random bytes, alignment
    uint64_t base = top - size;
    uint8_t *blk = kmalloc(size);
    uint64_t *ptrs = kmalloc((argc + envc + 1) * 8);
    memset(blk, 0, size);
    uint64_t sp = top;

    // 16 bytes for AT_RANDOM (stack protector canary)
    sp -= 16;
    for (int i = 0; i < 2; i++)
    {
        uint64_t r = random_u64();
        memcpy(blk + (sp - base) + 8 * i, &r, 8);
    }
    auxv[3] = sp;

    // AT_EXECFN: the program's absolute path (ld.so names it so; dladdr reports it)
    char *execfn[] = { (char *)path };
    push_strings(blk, base, &sp, execfn, 1, &auxv[5]);
    push_strings(blk, base, &sp, argv, argc, ptrs);
    push_strings(blk, base, &sp, envp, envc, ptrs + argc);
    sp = ALIGN_DOWN(sp - words * word, 16);

    uint8_t *w = blk + (sp - base);
    #define PUT(v) do { uint64_t value = (v); memcpy(w, &value, word); w += word; } while (0)
    PUT(argc);
    for (uint64_t i = 0; i < argc; i++)
        PUT(ptrs[i]);
    PUT(0);
    for (uint64_t i = 0; i < envc; i++)
        PUT(ptrs[argc + i]);
    PUT(0);
    for (uint64_t i = 0; i < aux_words; i++)
        PUT(aux[i]);
    for (uint64_t i = 0; i < sizeof(auxv) / 8; i++)
        PUT(auxv[i]);
    #undef PUT
    kfree(ptrs);

    int64_t err = 0;
    for (uint64_t off = 0; off < size && err == 0; off += PAGE_SIZE)
    {
        uint64_t phys = pmm_alloc_user();
        if (phys == 0)
            err = -ENOMEM;
        else
        {
            memcpy(PHYS_TO_VIRT(phys), blk + off, PAGE_SIZE);
            vmm_map_in(pml4, base + off, phys, PTE_USER | PTE_WRITE | PTE_NX);
        }
    }
    kfree(blk);
    *rsp = sp;
    return err;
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

// A program file to load: its vnode (with a reference) and its first bytes (ELF_HEAD_MAX at
// most), which hold the ELF headers.
struct program {
    struct vnode *file;
    uint8_t *head;
    size_t head_len;
};

static void program_close(struct program *prog)
{
    if (prog->file != NULL)
        vfs_put(prog->file);
    kfree(prog->head);
    *prog = (struct program){ 0 };
}

// Opens the program file at path (x permission needed): 0 or -errno.
static int64_t program_open(const char *path, struct program *prog)
{
    *prog = (struct program){ .file = vfs_lookup(path) };
    int64_t err = 0;
    if (prog->file == NULL)
        return -ENOENT;
    if (!vfs_permitted(prog->file, VFS_X))
        err = -EACCES;
    else if (prog->file->type != VFS_FILE || prog->file->size == 0)
        err = -ENOEXEC;
    else
    {
        prog->head_len = prog->file->size < ELF_HEAD_MAX ? prog->file->size : ELF_HEAD_MAX;
        prog->head = kmalloc(prog->head_len);
        if (vfs_read(prog->file, 0, prog->head, prog->head_len) != (int64_t)prog->head_len)
            err = -EIO;
    }
    if (err < 0)
        program_close(prog);
    return err;
}

// Builds a new address space and memory map running the ELF at path with argv and envp
// (kernel memory). 0 and the address space + start registers, or -errno. cred (NULL for the
// kernel's processes) is the caller's: a setuid or setgid program changes it.
// A dynamically linked program starts in its PT_INTERP (ld.so), loaded in the mmap area.
static int64_t load_program(const char *path, char *const argv[], char *const envp[],
                            uint64_t *pml4_out, struct interrupt_frame *frame, struct uspace *mem,
                            struct cred *cred, bool script_ok, bool no_setuid)
{
    uint64_t bytes = 0;
    int64_t argc = count_strings(argv, &bytes);
    int64_t envc = count_strings(envp, &bytes);
    bytes += strlen(path) + 1; // AT_EXECFN
    if (argc < 0 || envc < 0 || bytes > ARGS_MAX_BYTES)
        return -E2BIG;

    struct program prog, ld = { 0 };
    uint64_t span, ld_span = 0, interp_at, interp_len, ld_at, ld_len;
    int64_t err = program_open(path, &prog);
    if (err < 0)
        return err;
    if (script_ok && prog.head_len > 2 && prog.head[0] == '#' && prog.head[1] == '!')
    {
        // a script: "#!sh [arg]" runs sh [arg] path argv[1]... (one level: sh must be a program).
        // As on Linux, everything after sh is one argument.
        char line[128];
        size_t n = 0;
        while (2 + n < prog.head_len && prog.head[2 + n] != '\n' && n < sizeof(line) - 1)
        {
            line[n] = prog.head[2 + n];
            n++;
        }
        program_close(&prog);
        while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\t' || line[n - 1] == '\r'))
            n--;
        line[n] = '\0';
        char *sh = line, *arg = NULL;
        while (*sh == ' ' || *sh == '\t')
            sh++;
        for (char *s = sh; *s; s++)
            if (*s == ' ' || *s == '\t')
            {
                *s++ = '\0';
                while (*s == ' ' || *s == '\t')
                    s++;
                arg = *s ? s : NULL;
                break;
            }
        if (*sh == '\0')
            return -ENOEXEC;

        char sh_path[VFS_PATH_MAX];
        ksnprintf(sh_path, sizeof(sh_path), "%s", sh);
        if (thread_current_process() != NULL && thread_current_process()->mem.linux_abi)
            linux_path(sh_path, 0); // its /bin/sh is Linux's
        char **args = kmalloc((argc + 3) * sizeof(char *));
        uint64_t k = 0;
        args[k++] = sh;
        if (arg != NULL)
            args[k++] = arg;
        args[k++] = (char *)path;
        for (int64_t i = 1; i < argc; i++)
            args[k++] = argv[i];
        args[k] = NULL;
        err = load_program(sh_path, args, envp, pml4_out, frame, mem, cred, false, no_setuid);
        kfree(args);
        return err;
    }
    err = elf_check(prog.head, prog.head_len, prog.file->size, &span, &interp_at, &interp_len);
    char full[VFS_PATH_MAX]; // the interpreter's name first, then the program's whole path
    const char *interp = err == 0 && interp_len > 0 ? full : NULL;
    if (interp != NULL && (interp_len > sizeof(full) || vfs_read(prog.file, interp_at, full, interp_len) != (int64_t)interp_len
                           || full[interp_len - 1] != '\0'))
        err = -ENOEXEC;
    bool linux_abi = err == 0 && (elf_is_linux(prog.head, prog.head_len, interp) || strncmp(path, LINUX_ROOT "/", sizeof(LINUX_ROOT)) == 0);
#ifndef __x86_64__
    if (linux_abi)
        err = -ENOEXEC; // shortcut: linux.c knows x86_64's system call numbers only
#endif
    const struct process *caller = thread_current_process(); // NULL: the kernel starts init
    if (err == 0 && caller != NULL && caller->filter != NULL && sysfilter_is_linux(caller->filter) != linux_abi)
        err = -EPERM; // a call filter knows its own system's call numbers: the other's calls would slip through it
    char ld_path[VFS_PATH_MAX];
    if (err == 0 && interp != NULL)
    {
        size_t n = ksnprintf(ld_path, sizeof(ld_path), "%s%s", linux_abi ? LINUX_ROOT : "", interp);
        err = n < sizeof(ld_path) ? program_open(ld_path, &ld) : -ENAMETOOLONG;
    }
    memset(full, 0, sizeof(full));
    if (err == 0 && vfs_abspath(thread_current_process() != NULL ? thread_current_process()->cwd : "/", path, full) == 0)
        pcache_set_path(prog.file, full);
    if (err == 0 && ld.file != NULL)
        pcache_set_path(ld.file, ld_path);
    // the interpreter is position independent and has none of its own
    if (err == 0 && ld.file != NULL
        && (elf_check(ld.head, ld.head_len, ld.file->size, &ld_span, &ld_at, &ld_len) < 0 || ld_span == 0
            || ld_len != 0 || elf_is_32bit(ld.head) != elf_is_32bit(prog.head)))
        err = -ENOEXEC;
    if (err < 0)
    {
        program_close(&prog);
        program_close(&ld);
        return err;
    }
    uint32_t mode = prog.file->mode, owner = prog.file->uid, group = prog.file->gid;
    if (cred != NULL && (thread_current_process()->no_new_privs || no_setuid))
        mode &= ~(VFS_SETUID | VFS_SETGID); // no_new_privs (M38a), or a user traces it (M62): the caller's ids, not the file's

    const bool compat = elf_is_32bit(prog.head);
    *mem = (struct uspace){ .lock = MUTEX_INIT, .linux_abi = linux_abi, .compat = compat };
    _Static_assert(sizeof(mem->exe) == sizeof(full), "a path fits");
    memcpy(mem->exe, full, sizeof(full));
    uint64_t pml4 = vmm_new_address_space();
    struct elf_info info, ld_info = { 0 };
    uint64_t ld_base = 0;
    err = elf_load(pml4, prog.file, prog.head, prog.head_len, PIE_BASE + (random_u64() % 65536) * PAGE_SIZE,
                   USER_PROGRAM_LIMIT, mem, &info);
    if (err == 0)
        uspace_layout(mem, info.end);
    if (err == 0 && ld.file != NULL)
    {
        ld_base = uspace_find_gap(mem, ld_span);
        err = ld_base == 0 ? -ENOMEM
            : elf_load(pml4, ld.file, ld.head, ld.head_len, ld_base, compat ? USER_LIMIT32 : USER_LIMIT, mem, &ld_info);
    }
    program_close(&prog);
    program_close(&ld);

    // the stack: an area that fills in as it's used, with the start-up block there from the start.
    // ASLR: its top moves down by up to 256 MiB (16 bits)
    uint64_t stack_top = compat ? USER_LIMIT32 - (random_u64() % 2048) * PAGE_SIZE : USER_LIMIT - (random_u64() % 65536) * PAGE_SIZE;
    // AT_SECURE: ld.so then ignores LD_LIBRARY_PATH and LD_PRELOAD
    uint64_t secure = cred != NULL && (mode & (VFS_SETUID | VFS_SETGID));
    uint64_t aux[] = { AT_PHDR, info.phdr, AT_PHENT, info.phentsize, AT_PHNUM, info.phnum, AT_BASE, ld_base,
                       AT_ENTRY, info.entry, AT_SECURE, secure };
    uint64_t rsp;
    if (err == 0)
        err = uspace_add(mem, stack_top - USER_STACK_SIZE, stack_top, PROT_READ | PROT_WRITE);
    if (err == 0)
        err = push_args(pml4, stack_top, path, argv, argc, envp, envc, bytes, aux, sizeof(aux) / 8, compat, &rsp);
    mem->start_sp = err == 0 && !compat ? rsp : 0;
    if (err < 0)
    {
        vmm_free_address_space(pml4);
        uspace_free(mem);
        return err;
    }
    *pml4_out = pml4;
    *frame = user_frame(ld_base != 0 ? ld_info.entry : info.entry, rsp);
    if (compat)
        frame_set_32bit(frame);

    // a setuid (setgid) program runs as its file's owner (group); the saved ids follow, as POSIX says
    if (cred != NULL)
    {
        if (mode & VFS_SETUID)
            cred->euid = owner;
        if (mode & VFS_SETGID)
            cred->egid = group;
        cred->suid = cred->euid;
        cred->sgid = cred->egid;
    }
    return 0;
}

static struct process *process_alloc(const char *name)
{
    struct process *p = kmalloc(sizeof(*p));
    *p = (struct process){ .child_exited = WAITQ_INIT, .threads_left = WAITQ_INIT, .continued = WAITQ_INIT, .nthreads = 1,
                              .fd_lock = SPINLOCK_INIT, .nofile = { 1024, 1024 },
                              .nproc = { USER_PROCESSES, USER_PROCESSES }, .memlock = { 8 << 20, 8 << 20 }, .core = { 0, UINT64_MAX }, .mem.max = { UINT64_MAX, UINT64_MAX } };
    set_name(p, name);
    process_fds_grow(p, 0);
    return p;
}

void process_fds_grow(struct process *p, int64_t fd)
{
    int64_t cap = 64;
    while (cap <= fd)
        cap *= 2;
    if (cap <= __atomic_load_n(&p->fd_cap, __ATOMIC_RELAXED))
        return;
    struct file **fds = kmalloc(cap * sizeof(*fds)), **old_fds = fds;
    uint64_t *cloexec = kmalloc(cap / 8), *old_cloexec = cloexec;
    memset(fds, 0, cap * sizeof(*fds));
    memset(cloexec, 0, cap / 8);
    uint64_t flags = spin_lock_irqsave(&p->fd_lock);
    if (cap > p->fd_cap) // no other thread did it meanwhile
    {
        old_fds = p->fds;
        old_cloexec = p->cloexec;
        if (p->fd_cap > 0)
        {
            memcpy(fds, old_fds, p->fd_cap * sizeof(*fds));
            memcpy(cloexec, old_cloexec, p->fd_cap / 8);
        }
        p->fds = fds;
        p->cloexec = cloexec;
        p->fd_cap = cap;
    }
    spin_unlock_irqrestore(&p->fd_lock, flags);
    kfree(old_fds);
    kfree(old_cloexec);
}

struct dirs { char root[VFS_PATH_MAX], cwd[VFS_PATH_MAX]; };

// gives p a pid and makes it visible: in the process list and its parent's children. first: of its pid namespace
static void process_link(struct process *p, struct process *parent, bool first)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    p->pid = next_pid++;
    if (first)
        p->pid_base = p->pid - 1;
    else if (p->pid_base != 0) // the namespace ended while its parent was in fork: then so does it
    {
        struct process *q = processes;
        while (q != NULL && (q->pid != p->pid_base + 1 || q->zombie))
            q = q->next;
        if (q == NULL)
            p->pending |= 1ULL << SIGKILL;
    }
    if (p->dirs_shared != 0) // from here on it is told of changes; one made since it was copied it takes now
    {
        const struct dirs *d = parent->new_dirs;
        memcpy(p->root, d != NULL ? d->root : parent->root, sizeof(p->root));
        memcpy(p->cwd, d != NULL ? d->cwd : parent->cwd, sizeof(p->cwd));
    }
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

// makes the current thread one of p's, with tid and signal mask blocked: from now on signals can wake it
static void join_process(struct process *p, int64_t tid, uint64_t blocked, int64_t tracer, uint32_t opts, bool seized, bool *joined)
{
    thread_set_process(p);
    struct thread_user *u = me();
    uint64_t flags = spin_lock_irqsave(&process_lock);
    *u = (struct thread_user){ .tid = tid, .blocked = blocked, .restart_nr = -1, .trace_nr = -1, .orig_rax = -1, .next = p->threads };
    p->threads = thread_current();
    // traced from its first instruction (PTRACE_O_TRACEFORK, _TRACECLONE): by pid, the tracer may be gone by now
    for (struct process *t = processes; tracer != 0 && t != NULL; t = t->next)
        if (t->pid == tracer && !t->zombie)
        {
            u->tracer = t;
            u->trace_opts = opts;
            u->trace_seized = u->trace_interrupt = seized;
            if (!seized)
                u->pending |= 1ULL << SIGSTOP;
        }
    if (joined != NULL)
        __atomic_store_n(joined, true, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&process_lock, flags);
}

// first code of every process's first thread: runs in the kernel, then drops to ring 3
static void process_start(void *arg)
{
    struct process *p = arg;
    join_process(p, p->pid, p->start_blocked, p->start_tracer, p->start_trace_opts, p->start_seized, p->joined);
    p->joined = NULL;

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
    if (p->start_segs.compat)
        thread_set_segs(&p->start_segs);
    if (p->start_set_tid != 0)
        copy_to_user(p->start_set_tid, &(int32_t){ (int32_t)(p->pid - p->pid_base) }, sizeof(int32_t));

    signal_deliver(&f); // it may have been killed before it ever ran
    enter_user_frame(&f);
}

int64_t process_spawn(const char *path, char *const argv[])
{
    uint64_t pml4;
    struct interrupt_frame frame;
    struct uspace mem;
    char *no_env[] = { NULL };
    int64_t err = load_program(path, argv, no_env, &pml4, &frame, &mem, NULL, true, false);
    if (err < 0)
        return err;

    struct process *p = process_alloc(path); // cred all zero: root
    p->umask = 022;
    p->cwd[0] = '/';
    memcpy(mem.max, p->mem.max, sizeof(mem.max));
    p->mem = mem;
    p->pml4 = pml4;
    p->start_frame = kmalloc(sizeof(frame));
    *p->start_frame = frame;
    p->fds[0] = console_open();
    for (int fd = 1; fd <= 2; fd++)
    {
        file_ref(p->fds[0]);
        p->fds[fd] = p->fds[0];
    }

    process_link(p, NULL, false);
    int64_t pid = p->pid;
    init_process = p;
    // init begins the console's session; everything it starts inherits it (M26d)
    p->sid = pid;
    p->ctty = &console_tty;
    tty_ref(&console_tty);
    uint64_t flags = spin_lock_irqsave(&console_tty.lock);
    console_tty.session = pid;
    spin_unlock_irqrestore(&console_tty.lock, flags);
    thread_create(p->name, process_start, p, pml4);
    return pid;
}

// what is left of a process whose status was collected; not with process_lock held: letting go of a file may sleep
static void process_free(struct process *p)
{
    sysfilter_put(p->filter);
    pathrules_free(p->paths);
    group_put(p->group);
    kfree(p->fds);
    kfree(p->cloexec);
    kfree(p->new_dirs);
    kfree(p);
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
            process_free(p);
            return status;
        }

        spin_unlock_irqrestore(&process_lock, flags);
        wait_for_interrupt(); // shortcut: polls each tick; only kmain waits this way, for init
    }
}

// if the caller is traced with option opt, what a thread it makes starts with
static bool trace_inherit(uint32_t opt, int64_t *tracer, uint32_t *opts, bool *seized)
{
    struct thread_user *u = me();
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool on = u->tracer != NULL && (u->trace_opts & opt);
    *tracer = on ? u->tracer->pid : 0;
    *opts = u->trace_opts;
    *seized = u->trace_seized;
    spin_unlock_irqrestore(&process_lock, flags);
    return on;
}

// tells the tracer about the new thread tid, once that thread is there for its waitpid
static void trace_new(struct interrupt_frame *f, int event, int64_t tid, bool *joined)
{
    while (!__atomic_load_n(joined, __ATOMIC_ACQUIRE))
        thread_yield();
    trace_stop(f, W_STOPCODE(SIGTRAP) | event << 16, SIGTRAP, SIGTRAP | event << 8, 0, (uint64_t)tid);
}

// waits until nobody uses p's memory. Nobody new starts: p->zapper or p->execs is set
static void wait_visitors(struct process *p)
{
    while (__atomic_load_n(&p->visitors, __ATOMIC_ACQUIRE) != 0)
        thread_yield();
}

// vfork (M50a): the caller waits until the child has run execve or ended. The child has a copy of the memory, not the memory
// itself, so what it leaves in the caller's stack frames (posix_spawn's error) is brought back when it ends without execve.
struct vfork {
    int refs;                 // the caller's and the child's; all under process_lock
    bool done;
    struct waitq waiter;
    uint64_t at, len;         // the caller's stack from its rsp up
    uint64_t copied;          // bytes of it in stack
    uint8_t stack[2048];
};

static void vfork_put(struct vfork *v) // process_lock held
{
    if (--v->refs == 0)
        kfree(v);
}

static void vfork_done(struct process *p, bool copy)
{
    struct vfork *v = p->vfork;
    if (v == NULL)
        return;
    p->vfork = NULL;
    if (copy && copy_from_user(v->stack, v->at, v->len) == 0)
        v->copied = v->len;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    v->done = true;
    wake_all(&v->waiter);
    vfork_put(v);
    spin_unlock_irqrestore(&process_lock, flags);
}

static void vfork_wait(struct vfork *v)
{
    struct process *p = current();
    uint64_t flags = spin_lock_irqsave(&process_lock);
    while (!v->done && !zapped(p) && !(__atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & (1ULL << SIGKILL)))
        wait_on(&v->waiter, &process_lock);
    bool copy = v->done && v->copied > 0; // the child is through with it: only we touch it now
    spin_unlock_irqrestore(&process_lock, flags);
    if (copy)
        copy_to_user(v->at, v->stack, v->copied);
    flags = spin_lock_irqsave(&process_lock);
    vfork_put(v);
    spin_unlock_irqrestore(&process_lock, flags);
}

void process_set_dirs(const char *root, const char *cwd)
{
    struct process *p = current();
    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (root != NULL)
        ksnprintf(p->root, sizeof(p->root), "%s", root);
    ksnprintf(p->cwd, sizeof(p->cwd), "%s", cwd);
    for (struct process *q = processes; p->dirs_shared != 0 && q != NULL; q = q->next)
        if (q != p && q->dirs_shared == p->dirs_shared && !q->zombie)
        {
            struct dirs *d = q->new_dirs != NULL ? q->new_dirs : kmalloc(sizeof(*d));
            memcpy(d->root, p->root, sizeof(d->root));
            memcpy(d->cwd, p->cwd, sizeof(d->cwd));
            __atomic_store_n(&q->new_dirs, d, __ATOMIC_RELEASE);
        }
    spin_unlock_irqrestore(&process_lock, flags);
}

// at the start of a system call: only the process itself changes what its paths are resolved with
void process_take_dirs(void)
{
    struct process *p = current();
    if (__atomic_load_n(&p->new_dirs, __ATOMIC_ACQUIRE) == NULL)
        return;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct dirs *d = p->new_dirs;
    p->new_dirs = NULL;
    if (d != NULL)
    {
        memcpy(p->root, d->root, sizeof(p->root));
        memcpy(p->cwd, d->cwd, sizeof(p->cwd));
    }
    spin_unlock_irqrestore(&process_lock, flags);
    kfree(d);
}

static uint32_t next_pidns = 1, next_dirs = 1;

int64_t process_fork(struct interrupt_frame *f, uint64_t stack, uint64_t set_tid, uint64_t flags)
{
    if (__atomic_load_n(&process_count, __ATOMIC_RELAXED) >= PROCESS_MAX)
        return -EAGAIN;
    if (current()->cred.ruid != 0)
    {
        uint64_t n = 0, lock_flags = spin_lock_irqsave(&process_lock);
        for (struct process *p = processes; p != NULL; p = p->next)
            n += p->cred.ruid == current()->cred.ruid;
        spin_unlock_irqrestore(&process_lock, lock_flags);
        if (n >= current()->nproc[0])
            return -EAGAIN;
    }

    if (!group_task_new(current()->group))
        return -EAGAIN;
    uint64_t pml4;
    do
    {
        mutex_lock(&current()->mem.lock); // swap changes the page tables under it (M65)
        pml4 = vmm_fork_address_space();
        mutex_unlock(&current()->mem.lock);
    } while (pml4 == 0 && swap_wait());
    if (pml4 == 0)
    {
        group_task_end(current()->group);
        return -ENOMEM;
    }

    struct process *parent = current();
    struct process *child = process_alloc(parent->name);

    child->pgid = parent->pgid;
    child->sid = parent->sid;
    child->ctty = parent->ctty;
    if (child->ctty != NULL)
        tty_ref(child->ctty);
    child->cred = parent->cred;
    child->umask = parent->umask;
    memcpy(child->nofile, parent->nofile, sizeof(child->nofile));
    memcpy(child->nproc, parent->nproc, sizeof(child->nproc));
    memcpy(child->memlock, parent->memlock, sizeof(child->memlock));
    memcpy(child->core, parent->core, sizeof(child->core));
    child->no_new_privs = parent->no_new_privs;
    child->pidns = flags & FORK_NEWPID ? __atomic_fetch_add(&next_pidns, 1, __ATOMIC_RELAXED) : parent->pidns;
    child->pid_base = parent->pid_base;
    if ((flags & FORK_FS) && parent->dirs_shared == 0)
        parent->dirs_shared = __atomic_fetch_add(&next_dirs, 1, __ATOMIC_RELAXED);
    child->dirs_shared = flags & FORK_FS ? parent->dirs_shared : 0; // shortcut: umask, which Linux shares too, is each one's own
    child->login = parent->login;
    child->group = group_ref(parent->group);
    child->no_net = parent->no_net || (flags & FORK_NEWNET);
    child->own_root = parent->own_root;
    child->root_rdonly = parent->root_rdonly;
    memcpy(child->root, parent->root, sizeof(child->root));
    child->filter = sysfilter_ref(parent->filter);
    child->paths = pathrules_copy(parent->paths);
    child->cpu_ns = child->child_ns = 0;

    memcpy(child->cwd, parent->cwd, sizeof(child->cwd));
    memcpy(child->actions, parent->actions, sizeof(child->actions));
    child->start_blocked = me()->blocked;
    uspace_copy(&child->mem, &parent->mem);
    uint64_t fd_flags;
    for (;;)
    {
        fd_flags = spin_lock_irqsave(&parent->fd_lock);
        int64_t cap = parent->fd_cap;
        if (cap <= child->fd_cap)
            break;
        spin_unlock_irqrestore(&parent->fd_lock, fd_flags);
        process_fds_grow(child, cap - 1);
    }
    memcpy(child->cloexec, parent->cloexec, parent->fd_cap / 8);
    child->fd_free = parent->fd_free;
    for (int64_t fd = 0; fd < parent->fd_cap; fd++)
    {
        if (parent->fds[fd] != NULL)
        {
            file_ref(parent->fds[fd]);
            child->fds[fd] = parent->fds[fd];
        }
    }
    spin_unlock_irqrestore(&parent->fd_lock, fd_flags);

    child->start_frame = kmalloc(sizeof(*f));
    *child->start_frame = *f;
    child->start_frame->FRAME_RET = 0; // fork returns 0 in the child
    if (stack != 0)
        child->start_frame->FRAME_SP = stack;
    child->start_set_tid = set_tid;
    struct vfork *v = NULL;
    if (flags & FORK_VFORK)
    {
        uint64_t to_page_end = PAGE_SIZE - f->FRAME_SP % PAGE_SIZE; // the stack may end there
        v = child->vfork = kmalloc(sizeof(*v));
        *v = (struct vfork){ .refs = 2, .waiter = WAITQ_INIT, .at = f->FRAME_SP, .len = sizeof(v->stack) };
        if (to_page_end < v->len && !user_readable(f->FRAME_SP + to_page_end, 1))
            v->len = to_page_end;
    }
    child->start_fpu = kmalloc(sizeof(struct fpu_state)); // kmalloc gives 16-byte alignment
    fpu_save(child->start_fpu);
    child->start_fs_base = thread_fs_base();
    child->start_segs = thread_get_segs();
    child->pml4 = pml4;
    child->secure = parent->secure;
    bool joined = false;
    bool event = trace_inherit(PTRACE_O_TRACEFORK, &child->start_tracer, &child->start_trace_opts, &child->start_seized);
    child->joined = event ? &joined : NULL;

    process_link(child, parent, flags & FORK_NEWPID);
    int64_t pid = child->pid; // child stays until we wait for it, but read it before it runs anyway
    thread_create(child->name, process_start, child, pml4);
    if (event)
        trace_new(f, PTRACE_EVENT_FORK, pid, &joined);
    if (v != NULL)
        vfork_wait(v);
    return pid;
}

uint32_t process_uid(struct process *p)
{
    return p->cred.ruid;
}

int64_t process_rlimit(int resource, const uint64_t set[2], uint64_t old[2])
{
    struct process *p = current();
    uint64_t *limit = resource == SYS_RLIMIT_NPROC ? p->nproc : resource == SYS_RLIMIT_NOFILE ? p->nofile
        : resource == SYS_RLIMIT_MEMLOCK ? p->memlock : resource == SYS_RLIMIT_CORE ? p->core : resource == SYS_RLIMIT_AS ? p->mem.max : NULL;
    if (limit == NULL)
        return -EINVAL;
    uint64_t was[2] = { limit[0], limit[1] };
    if (set != NULL)
    {
        if (set[0] > set[1])
            return -EINVAL;
        if ((set[1] > limit[1] && p->cred.euid != 0) || (resource == SYS_RLIMIT_NOFILE && set[1] > FD_MAX))
            return -EPERM;
        limit[0] = set[0];
        limit[1] = set[1];
    }
    if (old != NULL)
        memcpy(old, was, sizeof(was));
    return 0;
}

int64_t process_execve(struct interrupt_frame *f, const char *path, char *const argv[], char *const envp[])
{
    uint64_t pml4;
    struct interrupt_frame frame;
    struct uspace mem;
    struct process *p = current();
    struct cred cred = p->cred;
    __atomic_fetch_add(&p->execs, 1, __ATOMIC_SEQ_CST); // no new tracer from here on: a setuid program must not get one
    uint64_t lock_flags = spin_lock_irqsave(&process_lock); // whoever was attaching has finished
    bool traced_by_user = false;
    for (struct thread *t = p->threads; t != NULL; t = thread_user(t)->next)
        traced_by_user |= thread_user(t)->tracer != NULL && thread_user(t)->tracer->cred.euid != 0;
    spin_unlock_irqrestore(&process_lock, lock_flags);
    int64_t err = load_program(path, argv, envp, &pml4, &frame, &mem, &cred, true, traced_by_user);
    if (err < 0)
    {
        __atomic_fetch_sub(&p->execs, 1, __ATOMIC_SEQ_CST);
        return err; // the old program carries on
    }

    if (!zap_others(p))
    {
        // another thread is exiting or running execve itself: this one goes
        vmm_free_address_space(pml4);
        uspace_free(&mem);
        thread_leave(p);
    }
    uint64_t flags = spin_lock_irqsave(&process_lock);
    p->zapper = NULL; // the new program may start threads again
    me()->tid = p->pid; // as on Linux, the thread that runs execve takes over the pid
    spin_unlock_irqrestore(&process_lock, flags);

    vfork_done(p, false);
    wait_visitors(p);
    memcpy(mem.max, p->mem.max, sizeof(mem.max)); // the limit outlives the program
    uspace_unmap_all(&p->mem); // MAP_SHARED changes reach their files
    uint64_t old = page_table_current() & PTE_ADDR;
    thread_set_cr3(pml4);
    vmm_put_address_space(old); // threads that just left may not have been reaped yet

    p->pml4 = pml4;
    p->cred = cred;
    p->secure = cred.euid != cred.ruid || cred.egid != cred.rgid;
    if (p->secure && p->dirs_shared != 0) // nobody changes directories under a setuid program
    {
        flags = spin_lock_irqsave(&process_lock);
        p->dirs_shared = 0;
        kfree(p->new_dirs);
        p->new_dirs = NULL;
        spin_unlock_irqrestore(&process_lock, flags);
    }
    mem.group = p->group;
    p->mem = mem;
    for (int sig = 0; sig < NSIG; sig++) // handlers are gone with the old program; ignoring stays
        if (p->actions[sig].handler != SIG_IGN)
            p->actions[sig] = (struct sys_sigaction){ .handler = SIG_DFL };
    fpu_restore(&fpu_default);
    thread_set_fs_base(0);
    if (mem.compat || thread_get_segs().compat)
        thread_set_segs(&(struct thread_segs){ .compat = mem.compat, SEGS_32BIT(mem.compat) });
    me()->clear_tid = me()->alt_size = 0;
    for (int64_t fd = 0; fd < p->fd_cap; fd++)
    {
        if (CLOEXEC_GET(p, fd))
        {
            if (p->fds[fd]->vnode != NULL)
                rlock_release(p->fds[fd]->vnode->dev, p->fds[fd]->vnode->ino, p->pid, false);
            file_unref(p->fds[fd]);
            p->fds[fd] = NULL;
        }
    }
    memset(p->cloexec, 0, p->fd_cap / 8);
    p->fd_free = 0;
    flags = spin_lock_irqsave(&process_lock);
    drop_timers(p, false);
    spin_unlock_irqrestore(&process_lock, flags);

    set_name(p, path);
    *f = frame; // syscall_entry returns into the new program
    __atomic_store_n(&p->execs, 0, __ATOMIC_SEQ_CST); // the other threads' are gone with them
    if (me()->tracer != NULL)
    {
        if (me()->trace_opts & PTRACE_O_TRACEEXEC)
            trace_stop(f, W_STOPCODE(SIGTRAP) | PTRACE_EVENT_EXEC << 16, SIGTRAP, SIGTRAP | PTRACE_EVENT_EXEC << 8, 0, (uint64_t)p->pid);
        else if (!me()->trace_seized)
            __atomic_fetch_or(&me()->pending, 1ULL << SIGTRAP, __ATOMIC_RELEASE);
    }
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
            if (c->exit_tracer != NULL)
                continue; // its tracer sees the status first
            if (!c->zombie)
            {
                int r = c->report;
                if (r != 0 && (options & (r == W_CONTINUED ? WCONTINUED : WUNTRACED)))
                {
                    c->report = 0;
                    int64_t child_pid = c->pid;
                    spin_unlock_irqrestore(&process_lock, flags);
                    *status = r;
                    return child_pid;
                }
                continue;
            }

            if (options & WNOWAIT) // it stays to be waited for
            {
                *status = c->status;
                int64_t child_pid = c->pid;
                spin_unlock_irqrestore(&process_lock, flags);
                return child_pid;
            }
            *link = c->sibling;
            unlink_from_list(c);
            me->child_ns += c->cpu_ns + c->child_ns;
            spin_unlock_irqrestore(&process_lock, flags);

            int64_t child_pid = c->pid;
            *status = c->status;
            process_free(c);
            return child_pid;
        }

        for (struct trace_exit **e = &me->trace_exits; *e != NULL; e = &(*e)->next)
        {
            struct trace_exit *gone = *e;
            if (pid != -1 && gone->tid != pid)
                continue;
            *e = gone->next;
            spin_unlock_irqrestore(&process_lock, flags);
            int64_t traced = gone->tid;
            kfree(gone);
            *status = W_EXITCODE(0);
            return traced;
        }
        // the threads it traces, children or not
        for (struct process *p = processes; p != NULL; p = p->next)
        {
            if (p->zombie)
            {
                if (p->exit_tracer != me || !wait_matches(p, pid, me))
                    continue;
                p->exit_tracer = NULL;
                int64_t traced = p->pid;
                *status = p->status;
                if (p->parent != NULL) // now it is the parent's turn; p may be gone after this
                {
                    send_signal(p->parent, SIGCHLD);
                    wake_all(&p->parent->child_exited);
                }
                spin_unlock_irqrestore(&process_lock, flags);
                return traced;
            }
            for (struct thread *t = p->threads; t != NULL; t = thread_user(t)->next)
            {
                struct thread_user *u = thread_user(t);
                if (u->tracer != me || !(pid > 0 ? u->tid == pid : wait_matches(p, pid, me)))
                    continue;
                any = true;
                if (u->trace_stopped && !u->trace_reported)
                {
                    u->trace_reported = true;
                    int64_t traced = u->tid;
                    *status = u->trace_status;
                    spin_unlock_irqrestore(&process_lock, flags);
                    return traced;
                }
            }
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

#define STOP_SIGNALS ((1ULL << SIGSTOP) | (1ULL << SIGTSTP) | (1ULL << SIGTTIN) | (1ULL << SIGTTOU))

static void send_signal(struct process *p, int sig);

// tells p's parent that p stopped or continued (report: W_STOPCODE or W_CONTINUED). process_lock held
static void report_to_parent(struct process *p, int report)
{
    p->report = report;
    struct process *parent = p->parent;
    if (parent == NULL)
        return;
    if (!(parent->actions[SIGCHLD].flags & SA_NOCLDSTOP))
        send_signal(parent, SIGCHLD);
    wake_all(&parent->child_exited);
}

// called with process_lock held
static void send_signal(struct process *p, int sig)
{
    if (p->zombie || sig == 0)
        return;
    // SIGCONT (and SIGKILL) end a stop, at once, whatever the handler; a stop cancels a pending SIGCONT
    if (sig == SIGCONT || sig == SIGKILL)
    {
        __atomic_fetch_and(&p->pending, ~STOP_SIGNALS, __ATOMIC_RELAXED);
        for (struct thread *t = p->threads; t != NULL; t = thread_user(t)->next)
            __atomic_fetch_and(&thread_user(t)->pending, ~STOP_SIGNALS, __ATOMIC_RELAXED);
        if (p->stopped)
        {
            p->stopped = false;
            if (sig == SIGCONT)
                report_to_parent(p, W_CONTINUED);
            wake_all(&p->continued);
        }
    }
    else if ((1ULL << sig) & STOP_SIGNALS)
        __atomic_fetch_and(&p->pending, ~(1ULL << SIGCONT), __ATOMIC_RELAXED);
    __atomic_fetch_or(&p->pending, 1ULL << sig, __ATOMIC_RELEASE);
    if (p->signalfds)
        poll_notify();
    // out of a blocking call, so it can act on it: the first thread that doesn't block it
    for (struct thread *t = p->threads; t != NULL; t = thread_user(t)->next)
    {
        if (!(((__atomic_load_n(&thread_user(t)->blocked, __ATOMIC_RELAXED) & ~thread_user(t)->sigwait) >> sig) & 1) || sig == SIGKILL)
        {
            thread_wake(t);
            break;
        }
    }
}

// thread_leave with process_lock held (taken with interrupts off, which stay off)
static __attribute__((noreturn)) void leave_locked(struct process *p)
{
    struct thread **link = &p->threads;
    while (*link != thread_current())
        link = &thread_user(*link)->next;
    *link = me()->next;
    kassert(p->nthreads > 1);
    __atomic_store_n(&p->nthreads, p->nthreads - 1, __ATOMIC_RELAXED);
    group_task_end(p->group);
    wake_all(&p->threads_left);
    struct process *tracer = me()->tracer;
    if (tracer != NULL)
    {
        if (me()->tid != p->pid) // that one's end is the process's
        {
            // shortcut: the status is always 0; keep the thread's own when a debugger shows it
            struct trace_exit *e = kmalloc(sizeof(*e));
            *e = (struct trace_exit){ .tid = me()->tid, .next = tracer->trace_exits };
            tracer->trace_exits = e;
            send_signal(tracer, SIGCHLD);
        }
        wake_all(&tracer->child_exited);
    }
    spin_unlock(&process_lock);
    thread_exit(); // the scheduler drops this thread's reference to the address space
}

// The current thread, one of p's, goes away. The last one must call process_exit instead.
static __attribute__((noreturn)) void thread_leave(struct process *p)
{
    spin_lock_irqsave(&process_lock); // interrupts stay off until this thread is gone
    leave_locked(p);
}

// Ends p's other threads, for exit and execve: true once the current thread is the only one,
// with p->zapper set to it. False if another thread is already doing this: the caller must leave.
static bool zap_others(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (p->zapper != NULL && p->zapper != thread_current())
    {
        spin_unlock_irqrestore(&process_lock, flags);
        return false;
    }
    p->zapper = thread_current();
    for (struct thread *t = p->threads; t != NULL; t = thread_user(t)->next)
        if (t != thread_current())
            thread_wake(t); // signal_pending() is now true for them, see zapped()
    while (p->nthreads > 1)
        wait_on(&p->threads_left, &process_lock); // not interruptible: the others go on their own
    spin_unlock_irqrestore(&process_lock, flags);
    return true;
}

// true if another thread is ending this one (zap_others)
static bool zapped(struct process *p)
{
    struct thread *z = __atomic_load_n(&p->zapper, __ATOMIC_ACQUIRE);
    return z != NULL && z != thread_current();
}

// what thread_start gets from clone
struct clone_start {
    struct process *p;
    int64_t tid;
    uint64_t blocked;
    uint64_t fs_base, clear_tid;
    struct thread_segs segs;
    int64_t tracer; // as struct process's start_tracer
    uint32_t trace_opts;
    bool seized, *joined;
    struct interrupt_frame frame;
    struct fpu_state fpu; // kmalloc gives 16-byte alignment
};

static void thread_start(void *arg)
{
    struct clone_start *s = arg;
    join_process(s->p, s->tid, s->blocked, s->tracer, s->trace_opts, s->seized, s->joined);
    struct interrupt_frame f = s->frame;
    fpu_restore(&s->fpu);
    thread_set_fs_base(s->fs_base);
    if (s->segs.compat)
        thread_set_segs(&s->segs);
    me()->clear_tid = s->clear_tid;
    kfree(s);
    signal_deliver(&f); // the process may have exited or been killed before it ever ran
    enter_user_frame(&f);
}

int64_t process_clone(struct interrupt_frame *f, uint64_t stack, uint64_t tls, uint64_t set_tid, uint64_t clear_tid, const struct thread_segs *segs)
{
    struct process *p = current();
    if (stack == 0 || stack >= USER_LIMIT || tls >= USER_LIMIT)
        return -EINVAL;
    if (__atomic_load_n(&process_count, __ATOMIC_RELAXED) >= PROCESS_MAX)
        return -EAGAIN; // shortcut: threads count against no limit but their group's; add one if a program fork-bombs with threads
    if (!group_task_new(p->group))
        return -EAGAIN;

    struct clone_start *s = kmalloc(sizeof(*s));
    *s = (struct clone_start){ .p = p, .blocked = me()->blocked, .fs_base = tls, .clear_tid = clear_tid, .frame = *f,
                               .segs = segs != NULL ? *segs : thread_get_segs() };
    bool joined = false, event = trace_inherit(PTRACE_O_TRACECLONE, &s->tracer, &s->trace_opts, &s->seized);
    s->joined = event ? &joined : NULL;
    s->frame.FRAME_RET = 0;
    s->frame.FRAME_SP = stack;
    fpu_save(&s->fpu);

    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (p->zapper != NULL) // the process is exiting or replacing its program
    {
        spin_unlock_irqrestore(&process_lock, flags);
        kfree(s);
        group_task_end(p->group);
        return -EAGAIN;
    }
    int64_t tid = s->tid = next_pid++; // tids and pids share one number space, as on Linux
    __atomic_store_n(&p->nthreads, p->nthreads + 1, __ATOMIC_RELAXED); // before it runs: zap_others waits for it
    spin_unlock_irqrestore(&process_lock, flags);

    uint64_t cr3 = page_table_current() & PTE_ADDR;
    if (set_tid != 0) // now: the thread may end, and clear_tid may be the same word, before we run again
        copy_to_user(set_tid, &(int32_t){ (int32_t)(tid - p->pid_base) }, sizeof(int32_t));
    vmm_ref_address_space(cr3); // the new thread's, dropped when it is reaped
    thread_create(p->name, thread_start, s, cr3);
    if (event)
        trace_new(f, PTRACE_EVENT_CLONE, tid, &joined);
    return tid;
}

void process_thread_exit(int status)
{
    struct process *p = current();
    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (p->nthreads > 1)
        leave_locked(p); // decided and done under one hold: two threads exiting at once can't both leave
    spin_unlock_irqrestore(&process_lock, flags);
    process_exit(status);
}

int64_t process_gettid(void)
{
    return me()->tid;
}

void process_exit(int status)
{
    struct process *p = current();
    if (me()->tracer != NULL && (me()->trace_opts & PTRACE_O_TRACEEXIT) && me()->trace_frame == NULL && !zapped(p))
    {
        struct interrupt_frame f = user_frame(0, 0); // shortcut: the registers of an exiting thread read as zeros
        trace_stop(&f, W_STOPCODE(SIGTRAP) | PTRACE_EVENT_EXIT << 16, SIGTRAP, SIGTRAP | PTRACE_EVENT_EXIT << 8, 0, (uint64_t)status);
    }
    if (!zap_others(p))
        thread_leave(p); // another thread is ending the process
    vfork_done(p, true);
    wait_visitors(p);

    for (int64_t fd = 0; fd < p->fd_cap; fd++)
    {
        if (p->fds[fd] != NULL)
        {
            file_unref(p->fds[fd]);
            p->fds[fd] = NULL;
        }
    }
    rlock_release(0, 0, p->pid, true); // the record locks go with the process
    if (p->ctty != NULL)
        drop_ctty(p);
    // free the pages now, not when the thread is reaped: the parent may need them as soon as it wakes.
    // The page tables go with the address space.
    uspace_unmap_all(&p->mem);

    spin_lock_irqsave(&process_lock); // interrupts stay off until this thread is gone

    if (p->pid_base != 0 && p->pid == p->pid_base + 1) // a pid namespace ends with its first process
        for (struct process *q = processes; q != NULL; q = q->next)
            if (q != p && q->pidns == p->pidns)
                send_signal(q, SIGKILL);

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

    if (p->parent != NULL)
    {
        // what a SIGCHLD handler is told (Linux's si_code, si_pid, si_uid and si_status). shortcut: signals carry
        // nothing with them, so this is the last child that ended; one SIGCHLD may stand for several anyway
        bool killed = (status & 0x7F) != 0;
        p->parent->child_info = (struct sys_siginfo){ .code = killed ? 2 : 1, // CLD_KILLED, CLD_EXITED
            .addr = (uint32_t)(p->pid - p->parent->pid_base) | (uint64_t)p->cred.ruid << 32, .pad = { killed ? status & 0x7F : (status >> 8) & 0xFF } };
    }
    p->zombie = true;
    group_task_end(p->group);
    drop_timers(p, true);
    p->status = status;
    trace_drop_all(p);
    if (me()->tracer != NULL && me()->tracer != p->parent)
    {
        p->exit_tracer = me()->tracer;
        send_signal(p->exit_tracer, SIGCHLD);
        wake_all(&p->exit_tracer->child_exited);
    }
    else if (p->parent != NULL)
    {
        send_signal(p->parent, SIGCHLD);
        wake_all(&p->parent->child_exited);
    }

    // From here the parent may free p. thread_exit only reads the thread, whose name points
    // into p, in a panic message that can't happen.
    spin_unlock(&process_lock);
    thread_exit();
}

// ---- timers that send signals (M50c) ----

struct ptimer {
    struct ptimer *next;
    int64_t id;
    int sig;
    uint64_t at, interval; // at 0: off
};
#define PTIMERS_MAX 64
#define TIMER_INTERVAL_MIN 100000 // 0.1 ms: a program can't keep the timer thread busy with ever shorter ones
static struct waitq timers_changed = WAITQ_INIT;
static bool timer_thread_runs; // under process_lock, like all of this

static void timer_thread(void *arg)
{
    (void)arg;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (;;)
    {
        uint64_t now = timer_ns(), next = UINT64_MAX;
        for (struct process *p = processes; p != NULL; p = p->next)
            for (struct ptimer *t = p->timers; t != NULL; t = t->next)
            {
                if (t->at != 0 && t->at <= now)
                {
                    // times missed meanwhile count as this one, as a pending signal is pending once
                    t->at = t->interval != 0 ? t->at + ((now - t->at) / t->interval + 1) * t->interval : 0;
                    send_signal(p, t->sig);
                }
                if (t->at != 0 && t->at < next)
                    next = t->at;
            }
        wait_on_until(&timers_changed, &process_lock, next);
    }
    spin_unlock_irqrestore(&process_lock, flags);
}

// process_lock held: ends p's timers; at execve setitimer's stays
static void drop_timers(struct process *p, bool all)
{
    for (struct ptimer **link = &p->timers; *link != NULL;)
    {
        struct ptimer *t = *link;
        if (all || t->id != PTIMER_ITIMER)
        {
            *link = t->next;
            kfree(t);
        }
        else
            link = &t->next;
    }
}

static struct ptimer **find_timer(int64_t id)
{
    struct ptimer **link = &current()->timers;
    while (*link != NULL && (*link)->id != id)
        link = &(*link)->next;
    return link;
}

static int64_t add_timer(int64_t id, int sig, bool tag)
{
    struct ptimer *t = kmalloc(sizeof(*t));
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int64_t n = 0, highest = 1;
    bool there = false;
    for (struct ptimer *o = current()->timers; o != NULL; o = o->next, n++)
    {
        highest = o->id > highest ? o->id : highest;
        there = there || o->id == id;
    }
    if (id < 0)
        id = ((highest | 1) + 1) | tag;
    bool ok = !there && n < PTIMERS_MAX;
    if (ok)
    {
        *t = (struct ptimer){ .next = current()->timers, .id = id, .sig = sig };
        current()->timers = t;
    }
    bool start = !timer_thread_runs;
    timer_thread_runs = true;
    spin_unlock_irqrestore(&process_lock, flags);
    if (!ok)
        kfree(t);
    if (start)
        thread_create("timers", timer_thread, NULL, 0);
    return ok || there ? id : -EAGAIN;
}

int64_t process_timer_new(int sig, bool tag)
{
    return sig < 0 || sig >= NSIG ? -EINVAL : add_timer(-1, sig, tag);
}

int64_t process_timer_set(int64_t id, uint64_t at, uint64_t interval)
{
    if (id == PTIMER_ITIMER && add_timer(id, SIGALRM, false) < 0)
        return -EAGAIN;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct ptimer *t = *find_timer(id);
    if (t != NULL)
    {
        t->at = at;
        t->interval = interval != 0 && interval < TIMER_INTERVAL_MIN ? TIMER_INTERVAL_MIN : interval;
        wake_all(&timers_changed);
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return t != NULL ? 0 : -EINVAL;
}

int64_t process_timer_get(int64_t id, uint64_t *left, uint64_t *interval)
{
    *left = *interval = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock), now = timer_ns();
    struct ptimer *t = *find_timer(id);
    if (t != NULL)
    {
        *left = t->at == 0 ? 0 : t->at > now ? t->at - now : 1;
        *interval = t->interval;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return t != NULL || id == PTIMER_ITIMER ? 0 : -EINVAL;
}

int64_t process_timer_delete(int64_t id)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct ptimer **link = find_timer(id), *t = id == PTIMER_ITIMER ? NULL : *link;
    if (t != NULL)
        *link = t->next;
    spin_unlock_irqrestore(&process_lock, flags);
    if (t == NULL)
        return -EINVAL;
    kfree(t);
    return 0;
}

// may the current process signal p? Linux's rule without capabilities: root, or a real or
// effective id that is p's real or saved id. Called with process_lock held
// M38b: a process in a pid namespace sees only that namespace's processes; the first one sees all
static bool visible(const struct process *p)
{
    const struct process *me = current();
    uint32_t ns = me != NULL ? me->pidns : 0; // a kernel thread sees all
    return ns == 0 || p->pidns == ns;
}

static bool may_signal(const struct process *p)
{
    const struct cred *c = current_cred();
    if (!visible(p))
        return false;
    return c->euid == 0 || c->ruid == p->cred.ruid || c->ruid == p->cred.suid
        || c->euid == p->cred.ruid || c->euid == p->cred.suid;
}

// Sends sig to every live process in group pgid, or with pgid 0 to every one but init and the
// caller (kill(-1)). checked: only those the caller may signal; -EPERM if that left none.
static int64_t kill_matching(int64_t pgid, int sig, bool checked)
{
    if (sig < 0 || sig >= NSIG)
        return -EINVAL;

    bool found = false, denied = false;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL; p = p->next)
    {
        if (p->zombie || !visible(p) || (pgid != 0 ? p->pgid != pgid : p == init_process || p == current()))
            continue;
        if (checked && !may_signal(p))
        {
            denied = true;
            continue;
        }
        send_signal(p, sig);
        found = true;
    }
    spin_unlock_irqrestore(&process_lock, flags);

    return found ? 0 : denied ? -EPERM : -ESRCH;
}

int64_t process_kill_group(int64_t pgid, int sig)
{
    return pgid <= 0 ? -EINVAL : kill_matching(pgid, sig, false);
}

int64_t process_kill(int64_t pid, int sig)
{
    if (pid == 0)
        return kill_matching(current()->pgid, sig, true);
    if (pid == -1)
        return kill_matching(0, sig, true);
    if (pid < 0)
        return pid == INT64_MIN ? -ESRCH : kill_matching(-pid, sig, true);
    if (sig < 0 || sig >= NSIG)
        return -EINVAL;

    int64_t err = -ESRCH;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL; p = p->next)
    {
        if (p->pid == pid && !p->zombie && visible(p))
        {
            err = may_signal(p) ? 0 : -EPERM;
            if (err == 0)
                send_signal(p, sig);
            break;
        }
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return err;
}

static bool oom_kill(struct group *g); // of g and below; NULL: of all

// Out of memory (M45b): SIGKILL to the process with the most pages mapped, not to whichever asked
// last, so one runaway program dies and the desktop goes on. Init (pid 1) is spared. -> true if
// the caller itself was picked (it dies on its way back to user mode).
bool process_oom_kill(void)
{
    return oom_kill(NULL);
}

bool process_group_oom(struct group *g)
{
    return oom_kill(g);
}

static bool oom_kill(struct group *g)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct process *victim = NULL;
    for (struct process *p = processes; p != NULL; p = p->next)
        if (!p->zombie && p->pid > 1 && group_within(p->group, g)
            && (victim == NULL || __atomic_load_n(&p->mem.resident, __ATOMIC_RELAXED) > victim->mem.resident))
            victim = p;
    char name[64];
    int64_t pid = 0;
    uint64_t kib = 0;
    bool self = victim == NULL || victim == current();
    if (victim != NULL)
    {
        memcpy(name, victim->name, sizeof(name));
        pid = victim->pid;
        kib = victim->mem.resident * (PAGE_SIZE / 1024);
        if (g != NULL && (__atomic_load_n(&victim->pending, __ATOMIC_RELAXED) & (1ULL << SIGKILL)))
            pid = 0; // on its way out already
        else
            group_killed(victim->group);
        send_signal(victim, SIGKILL);
    }
    spin_unlock_irqrestore(&process_lock, flags);
    if (pid != 0)
        kprintf("\n[out of memory%s: killing %s (pid %ld, %lu KiB)]\n", g != NULL ? " in its group" : "", name, pid, kib);
    return self;
}

int64_t process_number(int64_t pid)
{
    const struct process *me = current();
    if (me->pid_base == 0)
        return pid;
    int64_t n = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL && n == 0; p = p->next)
        if (p->pid == pid && p->pidns == me->pidns)
            n = pid - me->pid_base;
    spin_unlock_irqrestore(&process_lock, flags);
    return n;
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
    struct thread_user *u = me();
    if (old != NULL)
        *old = u->blocked;
    if (set == NULL)
        return 0;

    uint64_t s = *set & SIG_VALID & ~UNBLOCKABLE, b = u->blocked;
    switch (how)
    {
        case SIG_BLOCK:   b |= s; break;
        case SIG_UNBLOCK: b &= ~s; break;
        case SIG_SETMASK: b = s; break;
        default:          return -EINVAL;
    }
    __atomic_store_n(&u->blocked, b, __ATOMIC_RELAXED); // send_signal reads it
    return 0;
}

void process_mask_call(uint64_t mask)
{
    struct thread_user *u = me();
    u->saved_mask = u->blocked;
    u->mask_saved = true;
    __atomic_store_n(&u->blocked, mask & SIG_VALID & ~UNBLOCKABLE, __ATOMIC_RELAXED);
}

void process_mask_restore(void)
{
    struct thread_user *u = me();
    if (u->mask_saved)
        __atomic_store_n(&u->blocked, u->saved_mask, __ATOMIC_RELAXED);
    u->mask_saved = false;
}

static bool drops(struct process *p, int sig);

static bool ignores(struct process *p, int sig)
{
    if (me()->tracer != NULL)
        return false; // the tracer sees every signal; signal_deliver drops it then
    return drops(p, sig);
}

static bool drops(struct process *p, int sig)
{
    uint64_t h = p->actions[sig].handler;
    return h == SIG_IGN || (h == SIG_DFL && (sig == SIGCHLD || sig == SIGWINCH || sig == SIGCONT || sig == SIGURG));
}

// the signals sent to the current thread or its process, not blocked by the thread
static uint64_t unblocked(struct process *p)
{
    struct thread_user *u = me();
    return (__atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) | __atomic_load_n(&u->pending, __ATOMIC_ACQUIRE))
         & ~u->blocked;
}

// pending signals that are not blocked or ignored
static uint64_t actionable(struct process *p)
{
    uint64_t pending = unblocked(p);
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
    return p != NULL && (actionable(p) != 0 || zapped(p) || __atomic_load_n(&me()->trace_interrupt, __ATOMIC_ACQUIRE));
}

bool process_dying(void)
{
    struct process *p = current();
    if (p == NULL)
        return false;
    uint64_t deadly = zapped(p) ? 1 : 0;
    for (uint64_t bits = actionable(p) & ~STOP_SIGNALS; bits != 0; bits &= bits - 1)
        deadly |= p->actions[__builtin_ctzll(bits)].handler == SIG_DFL;
    return deadly != 0;
}

uint64_t process_pending(void)
{
    return __atomic_load_n(&current()->pending, __ATOMIC_ACQUIRE) | __atomic_load_n(&me()->pending, __ATOMIC_ACQUIRE);
}

int64_t process_sigwait(uint64_t set, uint64_t ns)
{
    struct process *p = current();
    struct thread_user *u = me();
    struct waitq wq = { 0 };
    uint64_t now = timer_ns(), deadline = ns > UINT64_MAX - now ? UINT64_MAX : now + ns;
    int64_t result = 0;
    set &= SIG_VALID & ~UNBLOCKABLE;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    u->sigwait = set;
    while (result == 0)
    {
        uint64_t mine = __atomic_load_n(&u->pending, __ATOMIC_ACQUIRE) & set, all = __atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & set;
        if (mine != 0 || all != 0)
        {
            uint64_t bit = 1ULL << __builtin_ctzll(mine != 0 ? mine : all);
            if (__atomic_fetch_and(mine != 0 ? &u->pending : &p->pending, ~bit, __ATOMIC_ACQ_REL) & bit) // else a thread took it just now
                result = __builtin_ctzll(bit);
        }
        else if (signal_pending())
            result = -EINTR;
        else if (timer_ns() >= deadline)
            result = -EAGAIN;
        else
            wait_on_until(&wq, &process_lock, deadline);
    }
    u->sigwait = 0;
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

// what push_signal_frame does for either kind of program: the frame's siginfo, and the state the handler runs in
static struct sys_siginfo frame_info(struct process *p, int sig, int code, uint64_t addr)
{
    struct sys_siginfo info = { .signo = sig, .code = code, .addr = addr };
    if (sig == SIGCHLD)
    {
        uint64_t flags = spin_lock_irqsave(&process_lock);
        info = p->child_info;
        spin_unlock_irqrestore(&process_lock, flags);
        info.signo = sig;
    }
    return me()->fault_info != NULL && me()->fault_info->signo == sig ? *me()->fault_info : info;
}

static void begin_handler(struct interrupt_frame *f, struct sys_sigaction *a, int sig, uint64_t sp)
{
    me()->mask_saved = false;
    frame_enter_handler(f, a->handler, a->restorer, sp);
    fpu_restore(&fpu_default);

    uint64_t b = me()->blocked | a->mask;
    if (!(a->flags & SA_NODEFER))
        b |= 1ULL << sig;
    __atomic_store_n(&me()->blocked, b, __ATOMIC_RELAXED);
    if (a->flags & SA_RESETHAND)
        *a = (struct sys_sigaction){ .handler = SIG_DFL };
}

// the call a handler with SA_RESTART interrupted is made again after it
static void restart_call(struct interrupt_frame *f, const struct sys_sigaction *a)
{
    int64_t restart = me()->restart_nr;
    if (me()->restart_always)
        frame_restart(f, (uint64_t)me()->trace_nr);
    else if (restart >= 0 && (a->flags & SA_RESTART))
        frame_restart(f, (uint64_t)restart);
    me()->restart_nr = me()->trace_nr = -1; // only the first handler restarts it
    me()->restart_always = false;
}

// ---- a 32-bit program's signal frames (M50b), as Linux lays them out ----

#ifdef __x86_64__
struct sigcontext32 {
    uint32_t gs, fs, es, ds, di, si, bp, sp, bx, dx, cx, ax, trapno, err, ip, cs, flags, sp_at_signal, ss, fpstate, oldmask, cr2;
};
// what the handler sees: its return address, its arguments and what they point to. Then what only we read.
// shortcut: fpstate is 0, so a handler can't look at the x87 and SSE registers; give it Linux's _fpstate if one needs them
struct frame32 { // a handler without SA_SIGINFO
    uint32_t restorer, sig;
    struct sigcontext32 sc;
    uint64_t mask;
    struct fpu_state fpu;
} __attribute__((packed));
struct rt_frame32 {
    uint32_t restorer, sig, info_at, uc_at;
    struct { int32_t signo, err, code; uint32_t fields[29]; } info;
    struct { uint32_t flags, link, stack_sp; int32_t stack_flags; uint32_t stack_size; struct sigcontext32 sc; uint64_t mask; } __attribute__((packed)) uc;
    struct fpu_state fpu;
} __attribute__((packed));
_Static_assert(sizeof(struct sigcontext32) == 88 && offsetof(struct rt_frame32, uc) == 144, "Linux's frames");

static bool push_signal_frame32(struct process *p, struct interrupt_frame *f, int sig, int code, uint64_t addr)
{
    struct sys_sigaction *a = &p->actions[sig];
    struct thread_user *u = me();
    bool alt = (a->flags & SA_ONSTACK) && u->alt_size != 0 && f->rsp - u->alt_sp > u->alt_size;
    bool rt = a->flags & 4; // SA_SIGINFO
    uint64_t top = alt ? u->alt_sp + u->alt_size : f->rsp, size = rt ? sizeof(struct rt_frame32) : sizeof(struct frame32);
    if (top > USER_LIMIT32 || top < 2 * PAGE_SIZE)
        return false;
    uint64_t sp = ALIGN_DOWN(top - size, 16) - 4; // the arguments, above the return address, are 16-byte aligned

    restart_call(f, a);
    struct sys_siginfo info = frame_info(p, sig, code, addr);
    struct thread_segs segs = thread_get_segs();
    uint64_t mask = (u->mask_saved ? u->saved_mask : u->blocked) >> 1;
    struct sigcontext32 sc = {
        segs.gs, segs.fs, segs.es, segs.ds, (uint32_t)f->rdi, (uint32_t)f->rsi, (uint32_t)f->rbp, (uint32_t)f->rsp, (uint32_t)f->rbx,
        (uint32_t)f->rdx, (uint32_t)f->rcx, (uint32_t)f->rax, (uint32_t)f->vector, (uint32_t)f->error_code, (uint32_t)f->rip, (uint32_t)f->cs,
        (uint32_t)(f->rflags & ~(me()->stepping ? RFLAGS_TF : 0)), (uint32_t)f->rsp, (uint32_t)f->ss, 0, (uint32_t)mask,
        sig == SIGSEGV || sig == SIGBUS ? (uint32_t)addr : 0,
    };
    // on the heap: with the 512 bytes of registers it would take much of the kernel stack
    union { struct frame32 plain; struct rt_frame32 rt; } *frame = kmalloc(sizeof(*frame));
    memset(frame, 0, sizeof(*frame));
    if (rt)
    {
        frame->rt.restorer = (uint32_t)a->restorer;
        frame->rt.sig = (uint32_t)sig;
        frame->rt.info_at = (uint32_t)(sp + offsetof(struct rt_frame32, info));
        frame->rt.uc_at = (uint32_t)(sp + offsetof(struct rt_frame32, uc));
        frame->rt.info.signo = sig;
        frame->rt.info.code = info.code;
        frame->rt.info.fields[0] = (uint32_t)info.addr; // a fault's address, or a child's pid, uid and status
        frame->rt.info.fields[1] = (uint32_t)(info.addr >> 32);
        frame->rt.info.fields[2] = (uint32_t)info.pad[0];
        frame->rt.uc.stack_sp = (uint32_t)u->alt_sp;
        frame->rt.uc.stack_size = (uint32_t)u->alt_size;
        frame->rt.uc.stack_flags = u->alt_size == 0 ? SS_DISABLE : 0;
        frame->rt.uc.sc = sc;
        frame->rt.uc.mask = mask;
    }
    else
    {
        frame->plain.restorer = (uint32_t)a->restorer;
        frame->plain.sig = (uint32_t)sig;
        frame->plain.sc = sc;
        frame->plain.mask = mask;
    }
    struct fpu_state fpu;
    fpu_save(&fpu);
    memcpy(rt ? (void *)&frame->rt.fpu : (void *)&frame->plain.fpu, &fpu, sizeof(fpu));
    int64_t err = copy_to_user(sp, frame, size);
    kfree(frame);
    if (err < 0)
        return false;

    f->rax = (uint64_t)sig;
    f->rdx = rt ? sp + offsetof(struct rt_frame32, info) : 0;
    f->rcx = rt ? sp + offsetof(struct rt_frame32, uc) : 0;
    f->cs = GDT_USER_CODE32 | 3;
    begin_handler(f, a, sig, sp);
    return true;
}

void process_sigreturn32(struct interrupt_frame *f, bool rt)
{
    // the handler's ret popped the restorer's address; the restorer of a plain frame also the signal's number
    uint64_t addr = (uint32_t)f->rsp - (rt ? 4 : 8);
    struct sigcontext32 sc;
    uint64_t mask;
    struct fpu_state fpu;
    if (copy_from_user(&sc, addr + (rt ? offsetof(struct rt_frame32, uc.sc) : offsetof(struct frame32, sc)), sizeof(sc)) < 0
        || copy_from_user(&mask, addr + (rt ? offsetof(struct rt_frame32, uc.mask) : offsetof(struct frame32, mask)), sizeof(mask)) < 0
        || copy_from_user(&fpu, addr + (rt ? offsetof(struct rt_frame32, fpu) : offsetof(struct frame32, fpu)), sizeof(fpu)) < 0)
        process_exit(W_SIGNALED(SIGSEGV));
    // shortcut: the segment registers stay as the handler leaves them
    f->rdi = sc.di, f->rsi = sc.si, f->rbp = sc.bp, f->rsp = sc.sp, f->rbx = sc.bx, f->rdx = sc.dx, f->rcx = sc.cx, f->rax = sc.ax;
    f->rip = sc.ip;
    f->cs = GDT_USER_CODE32 | 3;
    f->ss = GDT_USER_DATA | 3;
    f->rflags = (sc.flags & 0x40DD5) | 0x202;
    fpu_sanitize(&fpu);
    fpu_restore(&fpu);
    __atomic_store_n(&me()->blocked, (mask << 1) & SIG_VALID & ~UNBLOCKABLE, __ATOMIC_RELAXED);
}

#else
static bool push_signal_frame32(struct process *p, struct interrupt_frame *f, int sig, int code, uint64_t addr)
{
    (void)p, (void)f, (void)sig, (void)code, (void)addr;
    return false;
}
void process_sigreturn32(struct interrupt_frame *f, bool rt) { (void)f, (void)rt; }
#endif

// Points f at the handler for sig (code: si_code, 0 for a signal somebody sent), with a signal_frame below the user stack. False if the
// stack can't take it.
static bool push_signal_frame(struct process *p, struct interrupt_frame *f, int sig, int code, uint64_t addr)
{
    if (p->mem.compat)
        return push_signal_frame32(p, f, sig, code, addr);
    struct sys_sigaction *a = &p->actions[sig];
    struct thread_user *u = me();
    bool alt = (a->flags & SA_ONSTACK) && u->alt_size != 0 && f->FRAME_SP - u->alt_sp > u->alt_size; // not on it already
    uint64_t top = alt ? u->alt_sp + u->alt_size : f->FRAME_SP;
    uint64_t sp = signal_frame_at(top, alt);
    if (top < sizeof(struct signal_frame) + 4096 || !user_writable(sp, sizeof(struct signal_frame)))
        return false;

    struct signal_frame *frame = (struct signal_frame *)sp;
    restart_call(f, a);
    struct sys_siginfo info = frame_info(p, sig, code, addr);
    struct fpu_state fpu;
    fpu_save(&fpu);
    user_access_begin();
    signal_frame_save(frame, f, &fpu, a->restorer, sig == SIGSEGV || sig == SIGBUS ? addr : 0, me()->stepping);
    frame->info = info;
    frame->uc.stack_sp = u->alt_sp;
    frame->uc.stack_size = u->alt_size;
    frame->uc.stack_flags = u->alt_size == 0 ? SS_DISABLE : 0;
    frame->uc.sigmask[0] = (u->mask_saved ? u->saved_mask : u->blocked) >> 1; // sigset_t: bit n - 1 is signal n
    user_access_end();

    frame_call_handler(f, frame, sig);
    begin_handler(f, a, sig, sp);
    return true;
}

bool signal_fault(struct interrupt_frame *f, int sig, int code, uint64_t addr)
{
    struct process *p = current();
    if (me()->tracer != NULL)
    {
        int now = trace_stop(f, W_STOPCODE(sig), sig, code, addr, 0);
        if (now == 0 || now != sig) // the tracer dealt with it, or changed it: then like a signal sent to the thread
        {
            if (now != 0)
                __atomic_fetch_or(&me()->pending, 1ULL << now, __ATOMIC_RELEASE);
            signal_deliver(f);
            return true;
        }
    }
    uint64_t h = p->actions[sig].handler;
    if (h == SIG_DFL || h == SIG_IGN || ((me()->blocked >> sig) & 1))
        return false; // as Linux: a blocked or ignored fault signal kills
    if (!push_signal_frame(p, f, sig, code, addr))
        process_exit(W_SIGNALED(SIGSEGV));
    return true;
}

// ---- ptrace (M62) ----



// The current thread stops with wait status status and siginfo (sig, code, addr) until its tracer resumes it: the
// signal it is resumed with, or 0. At once 0 if nobody traces it (any more) or it is being ended.
static int trace_stop(struct interrupt_frame *f, int status, int sig, int code, uint64_t addr, uint64_t msg)
{
    struct process *p = current();
    struct thread_user *u = me();
    if (u->stepping)
    {
        frame_step(f, false); // the tracer's step, not something the program should see
        u->stepping = false;
    }
    struct fpu_state fpu;
    fpu_save(&fpu);
    struct sys_siginfo info = { .signo = sig, .code = code, .addr = addr };

    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = 0;
    if (u->tracer != NULL)
    {
        u->trace_frame = f;
        u->trace_fpu = &fpu;
        u->trace_info = &info;
        u->trace_fs_base = thread_fs_base();
        u->trace_status = status;
        u->trace_msg = msg;
        u->trace_sig = 0;
        u->trace_syscalls = false;
        u->trace_reported = false;
        u->trace_stopped = true;
        send_signal(u->tracer, SIGCHLD);
        wake_all(&u->tracer->child_exited);
        while (u->trace_stopped && !zapped(p)
               && !((__atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) | __atomic_load_n(&u->pending, __ATOMIC_ACQUIRE)) & (1ULL << SIGKILL)))
            wait_on(&u->trace_wait, &process_lock);
        u->trace_stopped = false;
        u->trace_frame = NULL;
        result = u->trace_sig;
        if (u->stepping)
            frame_step(f, true);
        if (thread_fs_base() != u->trace_fs_base)
            thread_set_fs_base(u->trace_fs_base);
    }
    spin_unlock_irqrestore(&process_lock, flags);
    fpu_restore(&fpu);
    return result;
}

// a stop cut a system call short and no handler runs: the call is made again, so the program doesn't notice.
// shortcut: a sleep or a poll starts over with its whole time; remember when it was to end if that shows
static void trace_restart(struct interrupt_frame *f)
{
    struct thread_user *u = me();
    if (u->trace_nr < 0 || f->FRAME_RET != (uint64_t)-EINTR)
        return;
    frame_restart(f, (uint64_t)u->trace_nr);
    u->trace_nr = u->restart_nr = -1;
    u->restart_always = false;
}

void process_trace_syscall(struct interrupt_frame *f)
{
    struct thread_user *u = me();
    if (u->tracer == NULL || !(u->trace_syscalls || u->stepping))
        return;
    if (u->trace_syscalls)
    {
        int sig = SIGTRAP | (u->trace_opts & PTRACE_O_TRACESYSGOOD ? 0x80 : 0);
        int give = trace_stop(f, W_STOPCODE(sig), SIGTRAP, sig, 0, 0);
        if (give > 0 && give < NSIG)
            __atomic_fetch_or(&u->pending, 1ULL << give, __ATOMIC_RELEASE);
    }
    else if (f->FRAME_RET != (uint64_t)-ENOSYS || u->orig_rax < 0) // the step over the syscall instruction ends at its exit
        trace_stop(f, W_STOPCODE(SIGTRAP), SIGTRAP, 2, f->FRAME_PC, 0);
}

// lets go of a thread, which runs on. process_lock held
static void trace_release(struct thread_user *u, int sig)
{
    u->tracer = NULL;
    u->trace_syscalls = u->trace_interrupt = u->stepping = false;
    u->trace_sig = sig;
    u->trace_stopped = false;
    wake_all(&u->trace_wait);
}

// tracer exits: what it traced runs on, or dies with it (PTRACE_O_EXITKILL). process_lock held
static void trace_drop_all(struct process *tracer)
{
    while (tracer->trace_exits != NULL)
    {
        struct trace_exit *e = tracer->trace_exits;
        tracer->trace_exits = e->next;
        kfree(e);
    }
    for (struct process *p = processes; p != NULL; p = p->next)
    {
        if (p->zombie)
        {
            if (p->exit_tracer == tracer)
            {
                p->exit_tracer = NULL;
                if (p->parent != NULL)
                {
                    send_signal(p->parent, SIGCHLD);
                    wake_all(&p->parent->child_exited);
                }
            }
            continue;
        }
        bool kill = false;
        for (struct thread *t = p->threads; t != NULL; t = thread_user(t)->next)
            if (thread_user(t)->tracer == tracer)
            {
                kill |= (thread_user(t)->trace_opts & PTRACE_O_EXITKILL) != 0;
                trace_release(thread_user(t), 0);
            }
        if (kill)
            send_signal(p, SIGKILL);
    }
}

// may the caller trace p and read and change its memory: 0 or -errno. process_lock held
static int64_t may_trace(struct process *p)
{
    struct process *self = current();
    const struct cred *c = &self->cred, *o = &p->cred;
    if (!visible(p))
        return -ESRCH;
    if (p == self || p == init_process || p->zapper != NULL || p->execs != 0)
        return -EPERM;
    if (self->filter != NULL && self->filter != p->filter)
        return -EPERM; // it could make the calls its own filter refuses (M38a)
    if (c->euid == 0)
        return 0;
    return !p->secure && c->euid == o->ruid && c->euid == o->euid && c->euid == o->suid
        && c->egid == o->rgid && c->egid == o->egid && c->egid == o->sgid ? 0 : -EPERM;
}

// the thread tid of a live process, or NULL. process_lock held
static struct thread_user *find_thread(int64_t tid, struct process **owner, struct thread **thread)
{
    for (struct process *p = processes; p != NULL; p = p->next)
        for (struct thread *t = p->zombie ? NULL : p->threads; t != NULL; t = thread_user(t)->next)
            if (thread_user(t)->tid == tid)
            {
                *owner = p;
                *thread = t;
                return thread_user(t);
            }
    return NULL;
}

// pid -1: whichever process the thread is of (Linux's tkill, with which a debugger stops one thread of another program)
int64_t process_tgkill(int64_t pid, int64_t tid, int sig)
{
    if (sig < 0 || sig >= NSIG || tid <= 0)
        return -EINVAL;
    struct process *p;
    struct thread *t;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct thread_user *u = find_thread(tid, &p, &t);
    int64_t err = u == NULL || !visible(p) || (pid != -1 && p->pid != pid) ? -ESRCH : p != current() && !may_signal(p) ? -EPERM : 0;
    if (err == 0 && (sig == SIGKILL || sig == SIGCONT))
        send_signal(p, sig); // these are for the whole process
    else if (err == 0 && sig != 0)
    {
        __atomic_fetch_or(&u->pending, 1ULL << sig, __ATOMIC_RELEASE);
        thread_wake(t);
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return err;
}

// p's memory, for a caller that counted itself in p->visitors, which this undoes
static int64_t visit_memory(struct process *p, uint64_t addr, void *buf, uint64_t len, bool write)
{
    thread_set_cr3(p->pml4);
    int64_t r = uspace_access(&p->mem, addr, buf, len, write);
    for (uint64_t va = addr & ~0xFFFULL; write && r > 0 && va < addr + (uint64_t)r; va += PAGE_SIZE) // a breakpoint
    {
        uint64_t e = vmm_user_entry(va);
        if ((e & PTE_PRESENT) && !(e & PTE_NX))
            code_sync(e & PTE_ADDR);
    }
    thread_set_cr3(current()->pml4);
    __atomic_fetch_sub(&p->visitors, 1, __ATOMIC_ACQ_REL);
    return r;
}

struct process *process_next(int64_t *after)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct process *best = NULL;
    for (struct process *p = processes; p != NULL; p = p->next)
        if (p->pid > *after && !p->zombie && p->execs == 0 && p->zapper == NULL && (best == NULL || p->pid < best->pid))
            best = p;
    if (best != NULL)
    {
        *after = best->pid;
        __atomic_fetch_add(&best->visitors, 1, __ATOMIC_ACQ_REL);
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return best;
}

void process_leave(struct process *p)
{
    __atomic_fetch_sub(&p->visitors, 1, __ATOMIC_ACQ_REL);
}

uint64_t process_address_space(struct process *p)
{
    return p->pml4;
}

int process_pins(struct process *p, struct vmm_pin *out, int max)
{
    int n = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct thread *t = p->threads; t != NULL && n >= 0; t = thread_user(t)->next)
    {
        struct thread_user *u = thread_user(t);
        uint32_t k = __atomic_load_n(&u->npins, __ATOMIC_SEQ_CST);
        if (k > THREAD_PINS || n + (int)k > max)
            n = -1;
        for (uint32_t i = 0; n >= 0 && i < k; i++)
            out[n++] = (struct vmm_pin){ u->pins[i].start, u->pins[i].end };
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return n;
}

// process pid with one more visitor, if the caller may trace it (its own memory: always)
static struct process *visit(int64_t pid, int64_t *err)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct process *p = processes;
    while (p != NULL && p->pid != pid)
        p = p->next;
    *err = p == NULL || p->zombie ? -ESRCH : p == current() && p->execs == 0 && p->zapper == NULL ? 0 : may_trace(p);
    if (*err == 0)
        __atomic_fetch_add(&p->visitors, 1, __ATOMIC_ACQ_REL);
    spin_unlock_irqrestore(&process_lock, flags);
    return *err == 0 ? p : NULL;
}

int64_t process_memory(int64_t pid, uint64_t addr, void *buf, uint64_t len, bool write)
{
    int64_t err;
    struct process *p = visit(pid, &err);
    return p != NULL ? visit_memory(p, addr, buf, len, write) : err;
}

// /proc/PID/auxv: found again on the program's own stack, behind argc, argv and envp (see push_args)
// shortcut: empty for a 32-bit program; when a debugger should follow one, read 4-byte words
int64_t process_auxv(int64_t pid, void *buf, uint64_t len)
{
    int64_t err;
    struct process *p = visit(pid, &err);
    if (p == NULL)
        return err;
    uint64_t at = p->mem.start_sp, word = 0;
    __atomic_fetch_sub(&p->visitors, 1, __ATOMIC_ACQ_REL);
    if (at == 0 || process_memory(pid, at, &word, 8, false) != 8 || word > USER_STACK_SIZE / 8)
        return 0;
    at += (1 + word + 1) * 8;
    do
    {
        if (process_memory(pid, at, &word, 8, false) != 8)
            return 0;
        at += 8;
    } while (word != 0);
    uint64_t n = 0;
    uint64_t pair[2] = { 1 };
    while (n + sizeof(pair) <= len && pair[0] != AT_NULL && process_memory(pid, at + n, pair, sizeof(pair), false) == sizeof(pair))
    {
        memcpy((uint8_t *)buf + n, pair, sizeof(pair));
        n += sizeof(pair);
    }
    return (int64_t)n;
}

int64_t process_exe(int64_t pid, char *buf, uint64_t size)
{
    int64_t err;
    struct process *p = visit(pid, &err);
    if (p == NULL)
        return err;
    uint64_t n = strlen(p->mem.exe);
    n = n < size ? n : size;
    memcpy(buf, p->mem.exe, n);
    __atomic_fetch_sub(&p->visitors, 1, __ATOMIC_ACQ_REL);
    return n > 0 ? (int64_t)n : -ENOENT;
}

int64_t process_cwd(int64_t pid, char *buf, uint64_t size)
{
    int64_t err;
    struct process *p = visit(pid, &err);
    if (p == NULL)
        return err;
    uint64_t n = strlen(p->cwd);
    n = n < size ? n : size;
    memcpy(buf, p->cwd, n);
    __atomic_fetch_sub(&p->visitors, 1, __ATOMIC_ACQ_REL);
    return (int64_t)n;
}

int64_t process_thread_owner(int64_t tid, bool *asleep)
{
    struct process *p;
    struct thread *t;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int64_t pid = find_thread(tid, &p, &t) != NULL ? p->pid : -1;
    if (pid >= 0 && asleep != NULL)
        *asleep = thread_asleep(t);
    spin_unlock_irqrestore(&process_lock, flags);
    return pid;
}

int64_t process_thread_at(int64_t pid, uint64_t index)
{
    int64_t tid = -1;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL; p = p->next)
        for (struct thread *t = p->pid == pid && !p->zombie ? p->threads : NULL; t != NULL && tid < 0; t = thread_user(t)->next)
            if (index-- == 0)
                tid = thread_user(t)->tid;
    spin_unlock_irqrestore(&process_lock, flags);
    return tid;
}

int64_t process_format_maps(int64_t pid, char *buf, size_t size)
{
    int64_t err;
    struct process *p = visit(pid, &err);
    if (p == NULL)
        return err;
    size_t n = uspace_format_maps(&p->mem, buf, size);
    __atomic_fetch_sub(&p->visitors, 1, __ATOMIC_ACQ_REL);
    return (int64_t)n;
}

static int64_t trace_attach(int64_t request, int64_t tid, uint64_t opts)
{
    struct process *p;
    struct thread *t;
    if (request == PTRACE_SEIZE && (opts & ~(uint64_t)PTRACE_O_SUPPORTED))
        return -EIO;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct thread_user *u = find_thread(tid, &p, &t);
    int64_t err = u == NULL ? -ESRCH : may_trace(p);
    if (err == 0 && u->tracer != NULL)
        err = -EPERM;
    if (err == 0)
    {
        u->tracer = current();
        u->trace_opts = request == PTRACE_SEIZE ? (uint32_t)opts : 0;
        u->trace_seized = request == PTRACE_SEIZE;
        u->trace_stopped = u->trace_syscalls = u->trace_interrupt = u->stepping = false;
        if (request == PTRACE_ATTACH)
            __atomic_fetch_or(&u->pending, 1ULL << SIGSTOP, __ATOMIC_RELEASE);
        thread_wake(t); // out of a blocking call, or a job control stop
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return err;
}

int64_t process_ptrace(int64_t request, int64_t tid, uint64_t addr, uint64_t data)
{
    struct process *self = current(), *p;
    struct thread *t;
    if (request == PTRACE_TRACEME)
    {
        uint64_t flags = spin_lock_irqsave(&process_lock);
        bool ok = me()->tracer == NULL && self->parent != NULL;
        if (ok)
        {
            me()->tracer = self->parent;
            me()->trace_opts = 0;
            me()->trace_seized = false;
        }
        spin_unlock_irqrestore(&process_lock, flags);
        return ok ? 0 : -EPERM;
    }
    if (request == PTRACE_ATTACH || request == PTRACE_SEIZE)
        return trace_attach(request, tid, data);

    // the user's structures are read before the lock is taken and written after it is let go: both may fault
    union {
        struct sys_user_regs regs;
        struct fpu_state fpu;
        struct sys_siginfo info;
        uint64_t word;
    } b;
    struct { uint64_t base, len; } iov = { data, 0 };
    if (request == PTRACE_GETREGSET || request == PTRACE_SETREGSET)
    {
        if (!user_readable(data, sizeof(iov)) || user_copy(&iov, (const void *)data, sizeof(iov)) < 0)
            return -EFAULT;
        if (addr != NT_PRSTATUS && addr != NT_PRFPREG)
            return -EINVAL;
        bool get = request == PTRACE_GETREGSET;
        request = addr == NT_PRSTATUS ? (get ? PTRACE_GETREGS : PTRACE_SETREGS) : get ? PTRACE_GETFPREGS : PTRACE_SETFPREGS;
        uint64_t whole = addr == NT_PRSTATUS ? sizeof(b.regs) : sizeof(b.fpu);
        if (iov.len < whole) // shortcut: whole register sets only (Linux copies part of one)
            return -EINVAL;
        if (!user_writable(data, sizeof(iov)))
            return -EFAULT;
        iov.len = whole;
        if (user_copy((void *)data, &iov, sizeof(iov)) < 0)
            return -EFAULT;
    }
    uint64_t in = request == PTRACE_SETREGS ? sizeof(b.regs) : request == PTRACE_SETFPREGS ? sizeof(b.fpu)
                : request == PTRACE_SETSIGINFO ? sizeof(b.info) : 0, out = 0;
    if (in > 0 && (!user_readable(iov.base, in) || user_copy(&b, (const void *)iov.base, in) < 0))
        return -EFAULT;

    int64_t err = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct thread_user *u = find_thread(tid, &p, &t);
    if (u == NULL || u->tracer != self || (!u->trace_stopped && request != PTRACE_KILL && request != PTRACE_INTERRUPT))
    {
        spin_unlock_irqrestore(&process_lock, flags);
        return -ESRCH;
    }
    switch (request)
    {
        case PTRACE_PEEKTEXT: case PTRACE_PEEKDATA: case PTRACE_POKETEXT: case PTRACE_POKEDATA:
        {
            bool write = request == PTRACE_POKETEXT || request == PTRACE_POKEDATA;
            if (p->zapper != NULL || p->execs != 0)
            {
                err = -ESRCH;
                break;
            }
            __atomic_fetch_add(&p->visitors, 1, __ATOMIC_ACQ_REL);
            spin_unlock_irqrestore(&process_lock, flags);
            b.word = data;
            if (visit_memory(p, addr, &b.word, sizeof(b.word), write) != sizeof(b.word))
                return -EIO;
            if (!write && (!user_writable(data, sizeof(b.word)) || user_copy((void *)data, &b.word, sizeof(b.word)) < 0))
                return -EFAULT;
            return 0;
        }
        case PTRACE_PEEKUSER: case PTRACE_POKEUSER:
        {
            struct sys_user_regs r;
            frame_get_regs(u->trace_frame, (uint64_t)u->orig_rax, u->trace_fs_base, &r);
            if (addr % 8 != 0 || addr >= USER_AREA_SIZE)
                err = -EIO;
            else if (request == PTRACE_PEEKUSER)
            {
                b.word = addr < sizeof(r) ? ((uint64_t *)&r)[addr / 8] : 0;
                out = sizeof(b.word);
            }
            else if (addr < sizeof(r))
            {
                ((uint64_t *)&r)[addr / 8] = data;
                err = (frame_set_regs(u->trace_frame, &r, &u->orig_rax, &u->trace_fs_base) ? 0 : -EIO);
            }
            else if (data != 0)
                err = -EIO; // shortcut: no debug registers, so no hardware watchpoints
            break;
        }
        case PTRACE_GETREGS:     frame_get_regs(u->trace_frame, (uint64_t)u->orig_rax, u->trace_fs_base, &b.regs); out = sizeof(b.regs); break;
        case PTRACE_SETREGS:     err = (frame_set_regs(u->trace_frame, &b.regs, &u->orig_rax, &u->trace_fs_base) ? 0 : -EIO); break;
        case PTRACE_GETFPREGS:   b.fpu = *u->trace_fpu; out = sizeof(b.fpu); break;
        case PTRACE_SETFPREGS:   fpu_sanitize(&b.fpu); *u->trace_fpu = b.fpu; break;
        case PTRACE_GETSIGINFO:  b.info = *u->trace_info; out = sizeof(b.info); break;
        case PTRACE_SETSIGINFO:  *u->trace_info = b.info; break;
        case PTRACE_GETEVENTMSG: b.word = u->trace_msg; out = sizeof(b.word); break;
        case PTRACE_SETOPTIONS:
            if (data & ~(uint64_t)PTRACE_O_SUPPORTED)
                err = -EINVAL;
            else
                u->trace_opts = (uint32_t)data;
            break;
        case PTRACE_CONT: case PTRACE_SYSCALL: case PTRACE_SINGLESTEP:
            if (data >= NSIG)
            {
                err = -EIO;
                break;
            }
            u->trace_syscalls = request == PTRACE_SYSCALL;
            u->stepping = request == PTRACE_SINGLESTEP;
            u->trace_sig = (int)data;
            u->trace_stopped = false;
            wake_all(&u->trace_wait);
            break;
        case PTRACE_DETACH:
            if (data >= NSIG)
                err = -EIO;
            else
                trace_release(u, (int)data);
            break;
        case PTRACE_KILL:
            send_signal(p, SIGKILL);
            thread_wake(t);
            break;
        case PTRACE_INTERRUPT:
            if (!u->trace_seized)
                err = -EIO;
            else if (!u->trace_stopped)
            {
                __atomic_store_n(&u->trace_interrupt, true, __ATOMIC_RELEASE);
                thread_wake(t);
            }
            break;
        default:
            err = -EIO;
            break;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    if (err == 0 && out > 0 && (!user_writable(iov.base, out) || user_copy((void *)iov.base, &b, out) < 0))
        return -EFAULT;
    return err;
}

#define BACKTRACE_MAX 32

void process_backtrace(const struct interrupt_frame *f)
{
    struct process *p = current();
    uint64_t pc = f->FRAME_PC, rbp = f->FRAME_FP;
    for (int n = 0; n < BACKTRACE_MAX; n++)
    {
        char where[VFS_PATH_MAX + 24];
        uspace_where(&p->mem, pc, where, sizeof(where));
        kprintf("[pid %ld #%d %s]\n", p->pid, n, where);

        uint64_t frame[2]; // the caller's rbp, then the return address
        if (rbp % 8 != 0 || !user_readable(rbp, sizeof(frame)) || user_copy(frame, (const void *)rbp, sizeof(frame)) < 0
            || frame[1] == 0)
            return;
        pc = frame[1] - 1; // the call, not the instruction after it
        if (frame[0] <= rbp) // the outermost frame, or not a frame pointer at all
            rbp = 1;
        else
            rbp = frame[0];
    }
}

// sleeps while p is stopped, until SIGCONT or SIGKILL, or another thread ends the process
static void wait_while_stopped(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    while (p->stopped && me()->tracer == NULL && !zapped(p) && !(__atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & (1ULL << SIGKILL)))
        wait_on(&p->continued, &process_lock);
    spin_unlock_irqrestore(&process_lock, flags);
}

void signal_deliver(struct interrupt_frame *f)
{
    struct process *p = current();
    if (p == NULL)
        return;
again:
    if (zapped(p))
        thread_leave(p);
    pay_group(p);
    // a stopped process's threads stop on their way back to user mode (blocked ones stay in the kernel)
    if (__atomic_load_n(&p->stopped, __ATOMIC_ACQUIRE) && me()->tracer == NULL)
    {
        wait_while_stopped(p);
        goto again;
    }
    if (__atomic_exchange_n(&me()->trace_interrupt, false, __ATOMIC_ACQ_REL) && me()->tracer != NULL)
    {
        trace_stop(f, W_STOPCODE(SIGTRAP) | PTRACE_EVENT_STOP << 16, SIGTRAP, SIGTRAP | PTRACE_EVENT_STOP << 8, 0, 0);
        trace_restart(f);
        goto again;
    }

    // ignored signals are dropped; blocked ones wait
    struct thread_user *u = me();
    uint64_t pending = unblocked(p);
    uint64_t act = actionable(p);
    if (pending & ~act)
    {
        __atomic_fetch_and(&p->pending, ~(pending & ~act), __ATOMIC_RELAXED);
        __atomic_fetch_and(&u->pending, ~(pending & ~act), __ATOMIC_RELAXED);
    }
    if (act == 0)
        return;

    if (act & (1ULL << SIGKILL))
        process_exit(W_SIGNALED(SIGKILL));

    int sig = __builtin_ctzll(act);
    uint64_t bit = 1ULL << sig;
    // the thread's own first; a process signal goes to whichever thread takes it first
    if (!(__atomic_fetch_and(&u->pending, ~bit, __ATOMIC_ACQ_REL) & bit)
        && !(__atomic_fetch_and(&p->pending, ~bit, __ATOMIC_ACQ_REL) & bit))
        return;
    if (u->tracer != NULL)
    {
        sig = trace_stop(f, W_STOPCODE(sig), sig, 0, 0, 0); // the tracer passes it on, changes it or drops it (0)
        if (sig == 0 || drops(p, sig))
        {
            trace_restart(f);
            goto again;
        }
        bit = 1ULL << sig;
        // shortcut: a job control stop of a traced program is the tracer's alone: no one else is told, and
        // resuming the program ends it (Linux keeps the group stopped; PTRACE_LISTEN is missing for the same reason)
        if (p->actions[sig].handler == SIG_DFL && (bit & STOP_SIGNALS) && u->tracer != NULL)
        {
            trace_stop(f, W_STOPCODE(sig) | (u->trace_seized ? PTRACE_EVENT_STOP << 16 : 0), sig, 0, 0, 0);
            trace_restart(f);
            goto again;
        }
        if (bit & (1ULL << SIGKILL))
            process_exit(W_SIGNALED(SIGKILL));
    }
    if (p->actions[sig].handler == SIG_DFL && (bit & STOP_SIGNALS))
    {
        uint64_t flags = spin_lock_irqsave(&process_lock);
        if (!p->stopped && !(__atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & (1ULL << SIGCONT)))
        {
            p->stopped = true;
            report_to_parent(p, W_STOPCODE(sig));
        }
        spin_unlock_irqrestore(&process_lock, flags);
        goto again;
    }
    if (p->actions[sig].handler == SIG_DFL)
        process_exit(W_SIGNALED(sig) | (process_core_dump(f, sig) ? 0x80 : 0)); // WCOREDUMP
    if (!push_signal_frame(p, f, sig, 0, 0))
        process_exit(W_SIGNALED(SIGSEGV));
    // one handler at a time: the next pending one is delivered when this one returns (sigreturn)
}

void process_sigreturn(struct interrupt_frame *f)
{
    uint64_t addr = signal_frame_of(f);
    if (!user_readable(addr, sizeof(struct signal_frame)))
        process_exit(W_SIGNALED(SIGSEGV));

    // copied out first: the user's rsp (and so the frame) may be misaligned
    struct signal_frame frame;
    struct fpu_state fpu;
    user_access_begin();
    memcpy(&frame, (const void *)addr, sizeof(frame));
    user_access_end();
    struct interrupt_frame regs = *f;
    uint64_t blocked = frame.uc.sigmask[0] << 1;
    if (!signal_frame_load(&frame, &regs, &fpu))
        process_exit(W_SIGNALED(SIGSEGV));

    *f = regs;
    fpu_restore(&fpu);
    __atomic_store_n(&me()->blocked, blocked & SIG_VALID & ~UNBLOCKABLE, __ATOMIC_RELAXED);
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

const struct cred *current_cred(void)
{
    static const struct cred kernel_cred; // all ids 0: root
    struct process *p = current();
    return p != NULL ? &p->cred : &kernel_cred;
}

// setuid(2) and setgid(2) on one set of ids (real, effective, saved): root sets all three,
// anyone else only the effective one, and only to the real or the saved id
static int64_t set_id(uint32_t *real, uint32_t *effective, uint32_t *saved, uint64_t id)
{
    if (id >= UINT32_MAX) // -1 is "no id" in chown, never an id
        return -EINVAL;
    if (current()->cred.euid == 0)
        *real = *effective = *saved = (uint32_t)id;
    else if (id == *real || id == *saved)
        *effective = (uint32_t)id;
    else
        return -EPERM;
    return 0;
}

int64_t process_setuid(uint64_t uid)
{
    struct cred *c = &current()->cred;
    current()->secure = true; // its memory may hold what only the old user may see, until the next execve
    return set_id(&c->ruid, &c->euid, &c->suid, uid);
}

int64_t process_setgid(uint64_t gid)
{
    struct cred *c = &current()->cred;
    return set_id(&c->rgid, &c->egid, &c->sgid, gid);
}

// seteuid/setegid: root may set the effective id to anything, others to the real or the saved one
static int64_t set_effective(uint32_t *real, uint32_t *effective, uint32_t *saved, uint32_t root_check, uint64_t id)
{
    if (id > UINT32_MAX)
        return -EINVAL;
    if (root_check != 0 && id != *real && id != *effective && id != *saved)
        return -EPERM;
    *effective = (uint32_t)id;
    return 0;
}

int64_t process_seteuid(uint64_t uid)
{
    current()->secure = true; // as process_setuid
    struct cred *c = &current()->cred;
    return set_effective(&c->ruid, &c->euid, &c->suid, c->euid, uid);
}

int64_t process_setegid(uint64_t gid)
{
    struct cred *c = &current()->cred;
    return set_effective(&c->rgid, &c->egid, &c->sgid, c->euid, gid); // groups follow the user id's privilege
}

int64_t process_setgroups(uint64_t n, const uint32_t *groups)
{
    struct cred *c = &current()->cred;
    if (c->euid != 0)
        return -EPERM;
    if (n > SYS_NGROUPS)
        return -EINVAL;
    for (uint64_t i = 0; i < n; i++)
        if (groups[i] == UINT32_MAX)
            return -EINVAL;
    memcpy(c->groups, groups, n * sizeof(uint32_t));
    c->ngroups = (uint32_t)n;
    return 0;
}

bool cred_in_group(const struct cred *c, uint32_t gid)
{
    for (uint32_t i = 0; i < c->ngroups; i++)
        if (c->groups[i] == gid)
            return true;
    return false;
}

// ---- sessions and controlling terminals (M26d) ----

// p (the caller) lets go of its controlling terminal; a session leader also ends the session's
// hold on it, and its foreground group gets SIGHUP, as on Linux
// shortcut: orphaned process groups get no SIGHUP/SIGCONT, and tcsetpgrp sends no SIGTTOU to a background caller
static void drop_ctty(struct process *p)
{
    struct tty *t = p->ctty;
    p->ctty = NULL;
    int64_t group = 0;
    if (p->sid == p->pid)
    {
        uint64_t flags = spin_lock_irqsave(&t->lock);
        if (t->session == p->sid)
        {
            group = t->foreground;
            t->session = 0;
            t->foreground = 0;
        }
        spin_unlock_irqrestore(&t->lock, flags);
    }
    tty_put(t);
    if (group > 0 && group != p->pgid) // shortcut: the leader's own group keeps running; Linux hangs it up too
        process_kill_group(group, SIGHUP);
}

int64_t process_setsid(void)
{
    struct process *p = current();
    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (p->pgid == p->pid)
    {
        spin_unlock_irqrestore(&process_lock, flags);
        return -EPERM; // a group leader: its group's other members would be left in the old session
    }
    p->sid = p->pgid = p->pid;
    struct tty *old = p->ctty;
    p->ctty = NULL;
    spin_unlock_irqrestore(&process_lock, flags);
    if (old != NULL)
        tty_put(old);
    return p->sid;
}

// M55a: /proc shows a user only their own processes (Linux's hidepid=2); root sees all
void process_charge(struct process *p, uint64_t ns)
{
    __atomic_fetch_add(&p->cpu_ns, ns, __ATOMIC_RELAXED);
    group_cpu(p->group, ns);
}

// Its group used more than its limits give (M60a): the thread waits here, on its way back to the program, where it holds nothing
// others need
static void pay_group(struct process *p)
{
    uint64_t debt;
    while (p->group != NULL && (debt = group_debt(p->group, timer_ns())) >= 1000000 && !zapped(p)
           && !(__atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & (1ULL << SIGKILL)))
        timer_sleep_ms(debt > 20000000 ? 20 : debt / 1000000);
}

int64_t process_group_join(struct group *g)
{
    struct process *p = current();
    struct group *old = p->group;
    if (p->nthreads > 1)
        return -EINVAL;
    if (!group_task_new(g))
        return -EAGAIN;
    mutex_lock(&p->mem.lock);
    group_memory(old, -(int64_t)p->mem.resident);
    group_memory(g, (int64_t)p->mem.resident);
    p->mem.group = group_ref(g);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    p->group = g;
    spin_unlock_irqrestore(&process_lock, flags);
    mutex_unlock(&p->mem.lock);
    group_task_end(old);
    group_put(old);
    return 0;
}

struct group *process_group_of(int64_t pid)
{
    struct group *g = NULL;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL; p = p->next)
        if (p->pid == pid && visible(p))
            g = group_ref(p->group);
    spin_unlock_irqrestore(&process_lock, flags);
    return g;
}

void process_group_kill(struct group *g, int sig)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL && sig != 0; p = p->next)
        if (!p->zombie && p != current() && p != init_process && group_within(p->group, g))
            send_signal(p, sig);
    spin_unlock_irqrestore(&process_lock, flags);
}

int64_t process_cpu_time(int64_t who)
{
    struct process *p = current();
    if (who != 0 && who != -1)
        return -EINVAL;
    return (int64_t)(who == 0 ? __atomic_load_n(&p->cpu_ns, __ATOMIC_RELAXED) + sched_running_ns() : p->child_ns);
}

int process_snapshot(struct process_info *out, int max)
{
    int n = 0;
    const struct cred *c = current_cred();
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL && n < max; p = p->next)
    {
        if (!visible(p) || (c->euid != 0 && p->cred.ruid != c->ruid && p->cred.ruid != c->euid))
            continue;
        struct process_info *i = &out[n++];
        *i = (struct process_info){ .pid = p->pid, .ppid = p->parent != NULL ? p->parent->pid : 0, .pgid = p->pgid,
                                    .sid = p->sid, .uid = p->cred.ruid, .nthreads = p->nthreads, .login = p->login, .confined = p->paths != NULL,
                                    .state = p->zombie ? 'Z' : p->stopped ? 'T' : 'R', .resident = p->zombie ? 0 : p->mem.resident,
                                    .cpu_ns = __atomic_load_n(&p->cpu_ns, __ATOMIC_RELAXED) };
        memcpy(i->name, p->name, sizeof(i->name));
        i->name[sizeof(i->name) - 1] = '\0';
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return n;
}

int process_unshare(uint64_t flags)
{
    struct process *p = current();
    if (flags & ~(uint64_t)(SYS_CLONE_NEWNS | SYS_CLONE_NEWPID | SYS_CLONE_NEWNET))
        return -EINVAL;
    if (p->cred.euid != 0 && !p->no_new_privs)
        return -EPERM; // a setuid program must never run in a tree someone else arranged
    if (flags & SYS_CLONE_NEWPID)
        p->pidns = __atomic_fetch_add(&next_pidns, 1, __ATOMIC_RELAXED);
    if (flags & SYS_CLONE_NEWNET)
        p->no_net = true;
    if (flags & SYS_CLONE_NEWNS)
        p->own_root = true;
    return 0;
}

int64_t process_login(uint64_t op, uint64_t id, uint64_t sig)
{
    static uint32_t next_login = 1;
    if (current_cred()->euid != 0 || current()->own_root)
        return -EPERM;
    if (op == SYS_LOGIN_NEW)
        return __atomic_fetch_add(&next_login, 1, __ATOMIC_RELAXED);
    if (id == 0 || id >= next_login)
        return -EINVAL;
    if (op == SYS_LOGIN_JOIN)
    {
        current()->login = id;
        return 0;
    }
    if (op != SYS_LOGIN_KILL || sig >= NSIG)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL; p = p->next)
        if (!p->zombie && p->login == id && p != current() && p != init_process)
            send_signal(p, sig);
    spin_unlock_irqrestore(&process_lock, flags);
    return 0;
}

int64_t process_getsid(int64_t pid)
{
    if (pid == 0)
        return current()->sid;
    int64_t result = -ESRCH;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (struct process *p = processes; p != NULL; p = p->next)
        if (p->pid == pid)
        {
            result = p->sid;
            break;
        }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

int process_tty_background(struct tty *t, int sig)
{
    struct process *p = current();
    int64_t fg = __atomic_load_n(&t->foreground, __ATOMIC_RELAXED);
    if (!process_has_ctty(t) || fg == 0 || p->pgid == fg)
        return 0;
    if (ignores(p, sig) || ((me()->blocked >> sig) & 1))
        return -EIO;
    kill_matching(p->pgid, sig, false);
    return -EINTR;
}

bool process_has_ctty(struct tty *t)
{
    struct process *p = current();
    return p != NULL && p->ctty == t /* none: the boot asks for a disk's passphrase */ && __atomic_load_n(&t->session, __ATOMIC_RELAXED) == p->sid;
}

int process_acquire_ctty(struct tty *t, bool steal)
{
    struct process *p = current();
    if (p->sid != p->pid)
        return -EPERM;
    if (p->ctty == t)
        return 0;
    if (p->ctty != NULL)
        return -EPERM;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    if (t->session != 0 && !(steal && p->cred.euid == 0))
    {
        spin_unlock_irqrestore(&t->lock, flags);
        return -EPERM;
    }
    t->session = p->sid;
    t->foreground = p->pgid;
    spin_unlock_irqrestore(&t->lock, flags);
    tty_ref(t);
    p->ctty = t;
    return 0;
}

int process_drop_ctty(struct tty *t)
{
    struct process *p = current();
    if (p->ctty != t)
        return -ENOTTY;
    drop_ctty(p);
    return 0;
}

struct tty *process_ctty(void)
{
    struct process *p = current();
    struct tty *t = p != NULL ? p->ctty : NULL;
    if (t != NULL)
        tty_ref(t);
    return t;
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

int process_page_fault(uint64_t addr, bool write, bool exec, int *code)
{
    struct uspace *mem = &current()->mem;
    enum fault_result r = uspace_fault(mem, addr, write, exec);
    // out of memory: drop unmapped file pages, else kill the biggest process and wait for
    // its memory, then try again (M45b); the caller dies if it is the biggest
    for (int tries = 0; r == FAULT_OOM && tries < 50; tries++)
    {
        if (pcache_evict() == 0)
        {
            if (tries % 10 == 0 && process_oom_kill())
                break;
            timer_sleep_ms(20);
        }
        r = uspace_fault(mem, addr, write, exec);
    }
    if (r == FAULT_BUS || r == FAULT_SEGV)
        *code = r == FAULT_BUS || uspace_mapped(mem, addr) ? 2 : 1; // BUS_ADRERR; SEGV_ACCERR, SEGV_MAPERR
    return r == FAULT_OK ? 0 : r == FAULT_OOM || r == FAULT_LIMIT ? SIGKILL : r == FAULT_BUS ? SIGBUS : SIGSEGV;
}
