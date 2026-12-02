#include <stdint.h>
#include "arch/x86_64/gdt.h"

struct tss {
    uint32_t reserved0;
    uint64_t rsp[3]; // stack used when an interrupt arrives from ring 0-2 (rsp[0] needed later)
    uint64_t reserved1;
    uint64_t ist[7]; // extra known-good stacks for selected interrupts
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb_offset;
} __attribute__((packed));

struct gdtr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

_Static_assert(sizeof(struct tss) == 104, "TSS must be 104 bytes");

static struct tss tss;

// separate stack for double faults, so a kernel stack overflow still gets reported
static uint8_t double_fault_stack[16384] __attribute__((aligned(16)));

static uint64_t gdt[7] = {
    0,                      // 0x00 null
    0x00AF9A000000FFFF,     // 0x08 kernel code: present, ring 0, executable, long mode
    0x00CF92000000FFFF,     // 0x10 kernel data: present, ring 0, writable
    0x00CFF2000000FFFF,     // 0x18 user data:   present, ring 3, writable
    0x00AFFA000000FFFF,     // 0x20 user code:   present, ring 3, executable, long mode
    0, 0,                   // 0x28 TSS descriptor (16 bytes), filled in gdt_init
};

uint64_t kernel_stack_top; // read by syscall_entry in usermode.S

void gdt_set_kernel_stack(uint64_t top)
{
    tss.rsp[0] = top; // used by the CPU for interrupts from ring 3
    kernel_stack_top = top; // used by our syscall entry
}

void gdt_init(void)
{
    tss.ist[0] = (uint64_t)(double_fault_stack + sizeof(double_fault_stack)); // IST1
    tss.iopb_offset = sizeof(tss);

    uint64_t base = (uint64_t)&tss;
    uint64_t limit = sizeof(tss) - 1;
    gdt[5] = (limit & 0xFFFF)
            | ((base & 0xFFFFFF) << 16)
            | (0x89ULL << 40)
            | (((limit >> 16) & 0xF) << 48)
            | (((base >> 24) & 0xFF) << 56);
    gdt[6] = base >> 32;

    struct gdtr gdtr = { sizeof(gdt) - 1, (uint64_t)gdt };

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