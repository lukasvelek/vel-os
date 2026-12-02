#include "arch/x86_64/percpu.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/fpu.h"

#define MSR_GS_BASE        0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102

static struct cpu bsp;   // the CPU we booted on; smp_init allocates the others

void cpu_init(struct cpu *cpu, uint32_t id)
{
    cpu->self = cpu;
    cpu->id = id;
    gdt_init(cpu);   // reloads the GS selector, which clears GS base, so set the base after
    wrmsr(MSR_GS_BASE, (uint64_t)cpu);
    wrmsr(MSR_KERNEL_GS_BASE, 0);   // the user's GS base; swapgs exchanges the two
    wrmsr(0xC0000100, 0);           // FS base: threads start with 0, the scheduler keeps it in step
    fpu_init_cpu();
}

void cpu_init_bsp(void)
{
    cpu_init(&bsp, 0);
}