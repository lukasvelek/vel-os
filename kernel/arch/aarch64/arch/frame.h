#pragma once
#include <stddef.h>
#include <stdint.h>
#include "arch/cpu.h"
#include "arch/fpu.h"
#include "arch/trap.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/uspace.h"

// What process.c does with a program's registers: kernel/arch/x86_64/arch/frame.h's functions.

#define PSTATE_USER 0xF0000000ULL // what a program may set: the condition flags
#define PSTATE_SS   (1ULL << 21)

static inline struct interrupt_frame user_frame(uint64_t pc, uint64_t sp)
{
    return (struct interrupt_frame){ .pc = pc, .sp = sp }; // pstate 0: EL0, interrupts on
}

static inline void frame_restart(struct interrupt_frame *f, uint64_t nr)
{
    f->x[8] = nr;
    f->x[0] = f->arg0;
    f->pc -= 4;
}

static inline void frame_step(struct interrupt_frame *f, bool on)
{
    f->pstate = on ? f->pstate | PSTATE_SS : f->pstate & ~PSTATE_SS; // trap.c turns stepping on on the way out
}

static inline void frame_set_32bit(struct interrupt_frame *f) { (void)f; }
#define SEGS_32BIT(on)
static inline bool frame_is_32bit(const struct interrupt_frame *f) { (void)f; return false; }

static inline void frame_args(const struct interrupt_frame *f, uint64_t a[6])
{
    a[0] = f->arg0; // a tracer's -ENOSYS may already be in x0
    for (int i = 1; i < 6; i++)
        a[i] = f->x[i];
}

// What a handler finds on its stack: Linux's order. x30 points at the restorer
struct signal_frame {
    struct sys_siginfo info;
    struct sys_ucontext uc;
    uint64_t chain[2]; // a frame record (x29, x30), so that a backtrace goes on through the handler
};

static inline uint64_t signal_frame_at(uint64_t top, bool alt)
{
    (void)alt; // no red zone
    return (top - sizeof(struct signal_frame)) & ~15ULL;
}

static inline uint64_t signal_frame_of(const struct interrupt_frame *f) { return f->sp; }

#define FPSIMD_MAGIC 0x46508001

static inline void signal_frame_save(struct signal_frame *frame, const struct interrupt_frame *f, const struct fpu_state *fpu, uint64_t restorer,
                                     uint64_t addr, bool stepping)
{
    (void)restorer;
    memset(&frame->uc, 0, sizeof(frame->uc));
    frame->uc.fault_address = addr;
    memcpy(frame->uc.regs, f->x, sizeof(frame->uc.regs));
    frame->uc.sp = f->sp;
    frame->uc.pc = f->pc;
    frame->uc.pstate = f->pstate & ~(stepping ? PSTATE_SS : 0);
    frame->uc.fp_magic = FPSIMD_MAGIC;
    frame->uc.fp_size = 528;
    frame->uc.fpsr = (uint32_t)fpu->fpsr;
    frame->uc.fpcr = (uint32_t)fpu->fpcr;
    memcpy(frame->uc.vregs, fpu->v, sizeof(fpu->v));
    frame->chain[0] = f->x[29];
    frame->chain[1] = f->pc;
}

static inline bool signal_frame_load(const struct signal_frame *frame, struct interrupt_frame *f, struct fpu_state *fpu)
{
    memcpy(f->x, frame->uc.regs, sizeof(frame->uc.regs));
    f->sp = frame->uc.sp;
    f->pc = frame->uc.pc;
    f->pstate = frame->uc.pstate & PSTATE_USER; // EL0 with interrupts on, whatever the frame says
    f->arg0 = f->x[0];
    fpu->fpsr = frame->uc.fpsr;
    fpu->fpcr = frame->uc.fpcr;
    memcpy(fpu->v, frame->uc.vregs, sizeof(fpu->v));
    return f->pc < USER_LIMIT && f->sp < USER_LIMIT;
}

static inline void frame_call_handler(struct interrupt_frame *f, struct signal_frame *frame, int sig)
{
    f->x[0] = (uint64_t)sig;
    f->x[1] = (uint64_t)&frame->info;
    f->x[2] = (uint64_t)&frame->uc;
    f->x[29] = (uint64_t)frame->chain;
}

static inline void frame_enter_handler(struct interrupt_frame *f, uint64_t handler, uint64_t restorer, uint64_t sp)
{
    f->pc = handler;
    f->sp = sp;
    f->x[30] = restorer;
}

// ---- ptrace ----

static inline void frame_get_regs(const struct interrupt_frame *f, uint64_t nr, uint64_t tls, struct sys_user_regs *r)
{
    (void)tls;
    memcpy(r->regs, f->x, sizeof(r->regs));
    if ((int64_t)nr >= 0 && f->x[0] == (uint64_t)-ENOSYS) // stopped on the way into a system call: x0 is still the argument
        r->regs[0] = f->arg0;
    r->sp = f->sp;
    r->pc = f->pc;
    r->pstate = f->pstate & PSTATE_USER;
}

static inline bool frame_set_regs(struct interrupt_frame *f, const struct sys_user_regs *r, int64_t *nr, uint64_t *tls)
{
    (void)tls;
    if (r->pc >= USER_LIMIT || r->sp >= USER_LIMIT)
        return false;
    bool entering = *nr >= 0 && f->x[0] == (uint64_t)-ENOSYS;
    memcpy(f->x, r->regs, sizeof(r->regs));
    f->arg0 = f->x[0];
    if (entering)
        f->x[0] = (uint64_t)-ENOSYS;
    f->sp = r->sp;
    f->pc = r->pc;
    f->pstate = r->pstate & PSTATE_USER;
    return true;
}
