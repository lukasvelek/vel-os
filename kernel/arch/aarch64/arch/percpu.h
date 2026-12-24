#pragma once

// Offsets into struct cpu used by vectors.S. Checked by _Static_assert below.
#define CPU_KERNEL_STACK_TOP 8
#define CPU_CURRENT 24
#define CPU_EMERGENCY_TOP 32

#ifndef __ASSEMBLER__
#include <stdint.h>
#include <stddef.h>
#include "arch/cpu.h"
#include "core/spinlock.h"

struct thread;

// Everything that exists once per CPU: TPIDR_EL1 points at it.
struct cpu {
    struct cpu *self;
    uint64_t kernel_stack_top;     // enter_user_frame starts the thread's stack over from here
    uint32_t id;                   // 0 = the CPU we booted on
    uint32_t pad;
    struct thread *current;        // thread running on this CPU
    uint64_t emergency_top;        // the stack for a thread that ran out of its own
    struct thread *idle;           // runs when there is nothing else to do
    uint64_t mpidr;
    volatile uint32_t *gicr;       // its interrupt redistributor (irq.c)
    uint16_t locks_held[LOCK_LEVELS]; // spinlocks this cpu holds, per level (the lock-order checker)
    uint8_t emergency_stack[16384] __attribute__((aligned(16)));
};

_Static_assert(offsetof(struct cpu, kernel_stack_top) == CPU_KERNEL_STACK_TOP, "update percpu.h");
_Static_assert(offsetof(struct cpu, current) == CPU_CURRENT, "update percpu.h");
_Static_assert(offsetof(struct cpu, emergency_top) == CPU_EMERGENCY_TOP, "update percpu.h");

static inline struct cpu *this_cpu(void)
{
    return (struct cpu *)read_sysreg(tpidr_el1);
}

// In the kernel SP_EL0 is free (we run on SP_EL1), so it holds the running thread: one instruction reads it, whatever cpu
// the thread is moved to around it. The user's is in the frame.
static inline struct thread *cpu_current(void)
{
    return (struct thread *)read_sysreg(sp_el0);
}

static inline void cpu_set_current(struct cpu *cpu, struct thread *t) // this cpu's
{
    cpu->current = t;
    write_sysreg(sp_el0, (uint64_t)t);
}

static inline void cpu_set_kernel_stack(uint64_t top) { this_cpu()->kernel_stack_top = top; }
void cpu_init(struct cpu *cpu, uint32_t id);
void cpu_init_bsp(void);   // must be the first thing kmain does: locks and kprintf need this_cpu()
#endif
