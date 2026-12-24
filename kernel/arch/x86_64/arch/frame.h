#pragma once
#include <stddef.h>
#include <stdint.h>
#include "arch/cpu.h"
#include "arch/fpu.h"
#include "arch/gdt.h"
#include "arch/trap.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/uspace.h"

// What process.c does with a program's registers. kernel/arch/aarch64/arch/frame.h has the same functions.

#define RFLAGS_TF (1ULL << 8)
#define RFLAGS_USER 0x40DD5 // what a program may set: arithmetic flags, TF, DF, AC

static inline struct interrupt_frame user_frame(uint64_t rip, uint64_t rsp)
{
    return (struct interrupt_frame){
        .rip = rip, .cs = GDT_USER_CODE | 3, .rflags = 0x202, // interrupts on
        .rsp = rsp, .ss = GDT_USER_DATA | 3,
    };
}

// a restartable system call that was interrupted is made again: its arguments are still in place
static inline void frame_restart(struct interrupt_frame *f, uint64_t nr)
{
    f->rax = nr;
    f->rip -= 2; // the length of syscall, and of int 0x80
}

static inline void frame_step(struct interrupt_frame *f, bool on) // one instruction, then SIGTRAP
{
    f->rflags = on ? f->rflags | RFLAGS_TF : f->rflags & ~RFLAGS_TF;
}

static inline void frame_set_32bit(struct interrupt_frame *f) { f->cs = GDT_USER_CODE32 | 3; } // a new 32-bit program's
#define SEGS_32BIT(on) .ds = (on) ? GDT_USER_DATA | 3 : 0, .es = (on) ? GDT_USER_DATA | 3 : 0
static inline bool frame_is_32bit(const struct interrupt_frame *f) { return f->cs == (GDT_USER_CODE32 | 3); }

static inline void frame_args(const struct interrupt_frame *f, uint64_t a[6]) // a system call's
{
    a[0] = f->rdi, a[1] = f->rsi, a[2] = f->rdx, a[3] = f->r10, a[4] = f->r8, a[5] = f->r9;
}

static inline uint64_t frame_caller(const struct interrupt_frame *f) { (void)f; return 0; } // of a function without a stack frame yet

// What a handler finds on its stack. rsp points at restorer when the handler starts, as
// if called from there, rsp % 16 == 8.
struct signal_frame {
    uint64_t restorer;           // the order is Linux's: glibc unwinds through it (pthread_cancel)
    struct sys_ucontext uc;      // what to go back to (registers, mask, fpu in uc.fpregs_mem)
    struct sys_siginfo info;
};

// the general registers in a ucontext's gregs, Linux's order (REG_R8 .. REG_RIP, REG_EFL)
static inline void regs_to_uc(const struct interrupt_frame *f, uint64_t *g)
{
    g[0] = f->r8;   g[1] = f->r9;   g[2] = f->r10;  g[3] = f->r11;
    g[4] = f->r12;  g[5] = f->r13;  g[6] = f->r14;  g[7] = f->r15;
    g[8] = f->rdi;  g[9] = f->rsi;  g[10] = f->rbp; g[11] = f->rbx;
    g[12] = f->rdx; g[13] = f->rax; g[14] = f->rcx; g[15] = f->rsp;
    g[16] = f->rip; g[17] = f->rflags; g[18] = 0x33; // CSGSFS: the user code segment
    g[19] = f->error_code; g[20] = f->vector;
}

static inline void uc_to_regs(const uint64_t *g, struct interrupt_frame *f)
{
    f->r8 = g[0];   f->r9 = g[1];   f->r10 = g[2];  f->r11 = g[3];
    f->r12 = g[4];  f->r13 = g[5];  f->r14 = g[6];  f->r15 = g[7];
    f->rdi = g[8];  f->rsi = g[9];  f->rbp = g[10]; f->rbx = g[11];
    f->rdx = g[12]; f->rax = g[13]; f->rcx = g[14]; f->rsp = g[15];
    f->rip = g[16]; f->rflags = g[17];
}

// where a struct signal_frame goes below top, the user's stack pointer (or the end of its other stack: alt)
static inline uint64_t signal_frame_at(uint64_t top, bool alt)
{
    return ((top - (alt ? 0 : 128) - sizeof(struct signal_frame)) & ~15ULL) - 8; // past the red zone
}

static inline uint64_t signal_frame_of(const struct interrupt_frame *f) // at sigreturn
{
    return f->rsp - 8; // the handler's ret popped the restorer address
}

// the user's memory (or a copy of the frame) and the registers, both ways; addr: where the fault was, or 0
static inline void signal_frame_save(struct signal_frame *frame, const struct interrupt_frame *f, const struct fpu_state *fpu, uint64_t restorer,
                                     uint64_t addr, bool stepping)
{
    frame->restorer = restorer;
    memset(&frame->uc, 0, offsetof(struct sys_ucontext, fpregs_mem));
    regs_to_uc(f, frame->uc.gregs);
    if (stepping)
        frame->uc.gregs[17] &= ~RFLAGS_TF; // the step is the tracer's, not the program's
    frame->uc.gregs[22] = addr; // REG_CR2
    frame->uc.fpregs = (uint64_t)frame->uc.fpregs_mem;
    memcpy(frame->uc.fpregs_mem, fpu, sizeof(*fpu));
}

// false: registers no program may have. The frame is user memory: never let it give kernel privileges or make iretq fault
static inline bool signal_frame_load(const struct signal_frame *frame, struct interrupt_frame *f, struct fpu_state *fpu)
{
    uc_to_regs(frame->uc.gregs, f); // the handler may have changed them (a SIGSEGV handler moving rip on)
    memcpy(fpu, frame->uc.fpregs_mem, sizeof(*fpu));
    if (f->rip >= USER_LIMIT || f->rsp >= USER_LIMIT)
        return false;
    f->cs = GDT_USER_CODE | 3;
    f->ss = GDT_USER_DATA | 3;
    f->rflags = (f->rflags & RFLAGS_USER) | 0x202; // arithmetic flags, TF, DF, AC; IF on, IOPL 0
    fpu_sanitize(fpu);
    return true;
}

static inline void frame_call_handler(struct interrupt_frame *f, struct signal_frame *frame, int sig)
{
    f->rdi = (uint64_t)sig;
    f->rsi = (uint64_t)&frame->info;
    f->rdx = (uint64_t)&frame->uc;
    f->rax = 0;
    f->cs = GDT_USER_CODE | 3; // the program may have jumped to 32-bit code by itself
}

static inline void frame_enter_handler(struct interrupt_frame *f, uint64_t handler, uint64_t restorer, uint64_t sp)
{
    (void)restorer; // it is on the stack
    f->rip = handler;
    f->rsp = sp;
    f->ss = GDT_USER_DATA | 3;
    f->rflags &= ~(1ULL << 10); // the ABI wants the direction flag clear
}

// ---- ptrace ----

// the segments as Linux numbers them: gdb tells 64-bit code by cs 0x33
static inline void frame_get_regs(const struct interrupt_frame *f, uint64_t nr, uint64_t tls, struct sys_user_regs *r)
{
    *r = (struct sys_user_regs){ f->r15, f->r14, f->r13, f->r12, f->rbp, f->rbx, f->r11, f->r10, f->r9, f->r8, f->rax, f->rcx,
        f->rdx, f->rsi, f->rdi, nr, f->rip, frame_is_32bit(f) ? 0x23 : 0x33, f->rflags, f->rsp, 0x2b, .fs_base = tls };
}

// false: registers no program may have
static inline bool frame_set_regs(struct interrupt_frame *f, const struct sys_user_regs *r, int64_t *nr, uint64_t *tls)
{
    if (r->rip >= USER_LIMIT || r->rsp >= USER_LIMIT || r->fs_base >= USER_LIMIT) // iretq and wrmsr must not fault
        return false;
    f->r15 = r->r15; f->r14 = r->r14; f->r13 = r->r13; f->r12 = r->r12; f->rbp = r->rbp; f->rbx = r->rbx;
    f->r11 = r->r11; f->r10 = r->r10; f->r9 = r->r9; f->r8 = r->r8; f->rax = r->rax; f->rcx = r->rcx;
    f->rdx = r->rdx; f->rsi = r->rsi; f->rdi = r->rdi; f->rip = r->rip; f->rsp = r->rsp;
    if (f->cs != (GDT_USER_CODE | 3)) // 32-bit code: iretq would fault on more
        f->rip = (uint32_t)f->rip, f->rsp = (uint32_t)f->rsp;
    f->rflags = (r->eflags & RFLAGS_USER) | 0x202; // the segments stay the user's
    *nr = (int64_t)r->orig_rax;
    *tls = r->fs_base;
    return true;
}
