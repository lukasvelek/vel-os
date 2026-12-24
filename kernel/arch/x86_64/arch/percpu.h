#pragma once

// Offsets into struct cpu used by assembly (usermode.S). Checked by _Static_assert below.
#define CPU_KERNEL_STACK_TOP 8
#define CPU_USER_RSP_SCRATCH 16

#ifndef __ASSEMBLER__
#include <stdint.h>
#include <stddef.h>
#include "arch/gdt.h"
#include "core/spinlock.h"

struct thread;

// Everything that exists once per CPU. While in the kernel, GS base points at the
// current CPU's struct cpu; swapgs swaps in the user's GS base on the way out.
struct cpu {
    struct cpu *self;              // this_cpu() reads %gs:0
    uint64_t kernel_stack_top;     // syscall_entry switches to this stack
    uint64_t user_rsp_scratch;     // syscall_entry parks the user stack pointer here
    uint32_t id;                   // 0 = the CPU we booted on
    struct thread *current;        // thread running on this CPU
    struct thread *idle;           // runs when there is nothing else to do
    uint64_t gdt[GDT_ENTRIES];
    struct tss tss;
    uint16_t locks_held[LOCK_LEVELS]; // spinlocks this cpu holds, per level (the lock-order checker)
    uint8_t double_fault_stack[16384] __attribute__((aligned(16)));
};

_Static_assert(offsetof(struct cpu, kernel_stack_top) == CPU_KERNEL_STACK_TOP, "update percpu.h");
_Static_assert(offsetof(struct cpu, user_rsp_scratch) == CPU_USER_RSP_SCRATCH, "update percpu.h");

static inline struct cpu *this_cpu(void)
{
    struct cpu *cpu;
    __asm__ volatile ("movq %%gs:0, %0" : "=r"(cpu));
    return cpu;
}


// The thread running on this cpu, read with ONE instruction: this_cpu()->current is two loads, and a
// preemption between them that moves the thread to another cpu leaves the first one's `current` (maybe the
// idle thread, with no process). Found in M30a/M30b by the symbolized panic of a rare ubsan null use.
static inline struct thread *cpu_current(void)
{
    struct thread *t;
    __asm__ volatile ("movq %%gs:%c1, %0" : "=r"(t) : "i"(__builtin_offsetof(struct cpu, current)));
    return t;
}
static inline void cpu_set_current(struct cpu *cpu, struct thread *t) { cpu->current = t; } // this cpu's

// Stack this CPU switches to when entering the kernel from user mode (interrupts and syscalls).
void cpu_set_kernel_stack(uint64_t top);
void cpu_init(struct cpu *cpu, uint32_t id); // loads this cpu's gdt/tss and points gs base at cpu
void cpu_init_bsp(void);   // must be the first thing kmain does: locks and kprintf need this_cpu()
#endif