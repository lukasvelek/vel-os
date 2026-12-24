// Core dumps (M62): what a program held when a signal killed it, for gdb, in /var/crash/core/NAME-PID.core. Off until the
// program's RLIMIT_CORE says how much (ulimit -c): the file holds its memory, passwords too.
#include <stdint.h>
#include <stdbool.h>
#include "arch/fpu.h"
#include "arch/frame.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "core/syscall_impl.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/heap.h"
#include "mm/uspace.h"
#include "mm/vmm.h"

#define NT_PRSTATUS 1
#define NT_FPREGSET 2
#define NT_AUXV     6
#define CORE_MAX    (1ULL << 30) // with ulimit -c unlimited
#define CHUNK       (64 * 1024)

struct ehdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct phdr { uint32_t type, flags; uint64_t offset, vaddr, paddr, filesz, memsz, align; };
struct prstatus { // Linux's elf_prstatus
    int32_t signo, code, err;
    int16_t cursig;
    uint64_t sigpend, sighold;
    int32_t pid, ppid, pgrp, sid;
    int64_t times[8];
    struct sys_user_regs regs;
    int32_t fpvalid;
};

static uint8_t *note(uint8_t *at, uint32_t type, const void *data, uint32_t size)
{
    uint32_t head[3] = { 5, size, type };
    memcpy(at, head, sizeof(head));
    memcpy(at + sizeof(head), "CORE", 5);
    memcpy(at + sizeof(head) + 8, data, size);
    return at + sizeof(head) + 8 + ALIGN_UP(size, 4);
}

// is there anything at addr? An anonymous page nobody touched stays a hole in the file
static bool touched(struct uspace *us, uint64_t addr)
{
    mutex_lock(&us->lock);
    bool there = vmm_user_entry(addr) != 0;
    mutex_unlock(&us->lock);
    return there;
}

// for the dying thread itself. shortcut: only its registers, and the process's other threads run on meanwhile; stop them
// first and write a note for each when a crash is hard to understand without them
bool process_core_dump(const struct interrupt_frame *f, int sig)
{
    struct process *p = thread_current_process();
    if (!((1ULL << sig) & (1ULL << SIGQUIT | 1ULL << SIGILL | 1ULL << SIGTRAP | 1ULL << SIGABRT | 1ULL << SIGBUS | 1ULL << SIGFPE | 1ULL << SIGSEGV | 1ULL << SIGSYS))
        || p->core[0] < PAGE_SIZE || p->secure || p->own_root || p->paths != NULL || p->mem.compat)
        return false;
    const char *slash = strrchr(p->name, '/');
    char path[128];
    ksnprintf(path, sizeof(path), "/var/crash/core/%s-%ld.core", slash != NULL ? slash + 1 : p->name, p->pid);
    struct vnode *file; // made with the user's own rights; never one that is there
    if (vfs_create(path, VFS_FILE, 0600, &file) < 0)
        return false;

    // the notes: registers, FPU state, auxiliary vector (where gdb learns the program's and ld.so's addresses)
    uint8_t *buf = kmalloc(CHUNK);
    memset(buf, 0, PAGE_SIZE);
    struct prstatus st = { .signo = sig, .cursig = (int16_t)sig, .pid = (int32_t)thread_user(thread_current())->tid, .pgrp = (int32_t)p->pgid,
                           .sid = (int32_t)p->sid, .fpvalid = 1 };
    frame_get_regs(f, (uint64_t)-1, thread_fs_base(), &st.regs);
    struct fpu_state fpu;
    fpu_save(&fpu);
    uint8_t aux[512];
    int64_t aux_len = process_auxv(p->pid, aux, sizeof(aux));
    uint8_t *end = note(buf, NT_PRSTATUS, &st, sizeof(st));
    end = note(end, NT_FPREGSET, &fpu, sizeof(fpu));
    if (aux_len > 0)
        end = note(end, NT_AUXV, aux, (uint32_t)aux_len);

    // the areas, as they are now: a page that goes while this runs is left out
    struct uspace *us = &p->mem;
    mutex_lock(&us->lock);
    uint64_t n = 0;
    for (struct vm_area *a = us->areas; a != NULL; a = a->next)
        n++;
    n = n < 0xFFF0 ? n : 0xFFF0; // phnum has 16 bits
    uint64_t heads = sizeof(struct ehdr) + (n + 1) * sizeof(struct phdr);
    struct phdr *ph = kmalloc((n + 1) * sizeof(*ph));
    bool *anon = kmalloc(n + 1);
    uint64_t limit = p->core[0] < CORE_MAX ? p->core[0] : CORE_MAX;
    uint64_t at = ALIGN_UP(heads + PAGE_SIZE, PAGE_SIZE);
    ph[0] = (struct phdr){ .type = 4, .offset = heads, .filesz = (uint64_t)(end - buf), .align = 4 };
    uint64_t i = 1;
    for (struct vm_area *a = us->areas; a != NULL && i <= n; a = a->next, i++)
    {
        uint64_t size = a->end - a->start;
        // a file's code is read from the file; so is what is past the limit, or gdb says it is missing
        uint64_t kept = (a->file != NULL && (a->prot & PROT_EXEC)) || at + size > limit ? 0 : size;
        ph[i] = (struct phdr){ .type = 1, .flags = (a->prot & PROT_READ ? 4 : 0) | (a->prot & PROT_WRITE ? 2 : 0) | (a->prot & PROT_EXEC ? 1 : 0),
                               .offset = at, .vaddr = a->start, .filesz = kept, .memsz = size, .align = PAGE_SIZE };
        anon[i] = a->file == NULL;
        at += kept;
    }
    mutex_unlock(&us->lock);

    struct ehdr eh = { .ident = { 0x7F, 'E', 'L', 'F', 2, 1, 1 }, .type = 4, .version = 1, .phoff = sizeof(eh), .ehsize = sizeof(eh),
                       .phentsize = sizeof(struct phdr), .phnum = (uint16_t)(n + 1),
#ifdef __x86_64__
                       .machine = 62 };
#else
                       .machine = 183 };
#endif
    bool ok = vfs_write(file, 0, &eh, sizeof(eh)) == sizeof(eh)
           && vfs_write(file, sizeof(eh), ph, (n + 1) * sizeof(*ph)) == (int64_t)((n + 1) * sizeof(*ph))
           && vfs_write(file, heads, buf, (uint64_t)(end - buf)) == end - buf;
    uint8_t zero = 0;
    ok = ok && vfs_write(file, at - 1, &zero, 1) == 1; // its whole length: what is not written below reads as zeros
    for (i = 1; i <= n && ok; i++)
        for (uint64_t off = 0; off < ph[i].filesz && ok;)
        {
            uint64_t len = 0;
            while (len < CHUNK && off + len < ph[i].filesz && (!anon[i] || touched(us, ph[i].vaddr + off + len))
                   && copy_from_user(buf + len, ph[i].vaddr + off + len, PAGE_SIZE) == 0)
                len += PAGE_SIZE;
            if (len > 0)
                ok = vfs_write(file, ph[i].offset + off, buf, len) == (int64_t)len;
            off += len < CHUNK ? len + PAGE_SIZE : len; // past the page that is not there
        }
    vfs_put(file);
    kfree(anon);
    kfree(ph);
    kfree(buf);
    if (!ok)
        vfs_unlink(path, false); // the disk is full: half a core helps nobody
    return ok;
}
