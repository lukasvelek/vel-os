#include "arch/x86_64/percpu.h"
#include "arch/x86_64/cpu.h"

#define MSR_GS_BASE        0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102

static struct cpu bsp;   // the CPU we booted on; the others get theirs in M8c

static void cpu_init(struct cpu *cpu, uint32_t id)
{
    cpu->self = cpu;
    cpu->id = id;
    gdt_init(cpu);   // reloads the GS selector, which clears GS base, so set the base after
    wrmsr(MSR_GS_BASE, (uint64_t)cpu);
    wrmsr(MSR_KERNEL_GS_BASE, 0);   // the user's GS base; swapgs exchanges the two
}

void cpu_init_bsp(void)
{
    cpu_init(&bsp, 0);
}