#include <stdint.h>
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/percpu.h"

struct gdtr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

// Same on every CPU; each CPU gets its own copy because the TSS descriptor differs.
static const uint64_t gdt_template[5] = {
    0,                      // 0x00 null
    0x00AF9A000000FFFF,     // 0x08 kernel code: present, ring 0, executable, long mode
    0x00CF92000000FFFF,     // 0x10 kernel data: present, ring 0, writable
    0x00CFF2000000FFFF,     // 0x18 user data:   present, ring 3, writable
    0x00AFFA000000FFFF,     // 0x20 user code:   present, ring 3, executable, long mode
};

void gdt_set_kernel_stack(uint64_t top)
{
    struct cpu *cpu = this_cpu();
    cpu->tss.rsp[0] = top;          // used by the CPU for interrupts from ring 3
    cpu->kernel_stack_top = top;    // used by our syscall entry
}

void gdt_init(struct cpu *cpu)
{
    for (int i = 0; i < 5; i++)
        cpu->gdt[i] = gdt_template[i];

    cpu->tss.ist[0] = (uint64_t)(cpu->double_fault_stack + sizeof(cpu->double_fault_stack)); // IST1
    cpu->tss.iopb_offset = sizeof(struct tss);

    uint64_t base = (uint64_t)&cpu->tss;
    uint64_t limit = sizeof(struct tss) - 1;
    cpu->gdt[5] = (limit & 0xFFFF)
            | ((base & 0xFFFFFF) << 16)
            | (0x89ULL << 40)
            | (((limit >> 16) & 0xF) << 48)
            | (((base >> 24) & 0xFF) << 56);
    cpu->gdt[6] = base >> 32;
    cpu->gdt[GDT_USER_CODE32 / 8] = 0x00CFFA000000FFFF; // present, ring 3, executable, 32-bit, 4 GiB

    struct gdtr gdtr = { sizeof(cpu->gdt) - 1, (uint64_t)cpu->gdt };

    __asm__ volatile (
        "lgdt %0\n"
        // reload CS with a far return: push new CS and the return address, then lretq
        "pushq %1\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "movw %w2, %%ax\n"
        "movw %%ax, %%ds\n"
        "movw %%ax, %%es\n"
        "movw %%ax, %%ss\n"
        "movw %%ax, %%fs\n"
        "movw %%ax, %%gs\n"
        "movw %w3, %%ax\n"
        "ltr %%ax\n"
        :
        : "m"(gdtr), "i"(GDT_KERNEL_CODE), "i"(GDT_KERNEL_DATA), "i"(GDT_TSS)
        : "rax", "memory"
    );
}