#pragma once
#include <stdint.h>

#define GDT_KERNEL_CODE 0x08
#define GDT_KERNEL_DATA 0x10
#define GDT_USER_DATA 0x18 // user data before user code; sysret expects that
#define GDT_USER_CODE 0x20
#define GDT_TSS 0x28
#define GDT_ENTRIES 7      // 5 segments + the 16-byte TSS descriptor

struct tss {
    uint32_t reserved0;
    uint64_t rsp[3]; // rsp[0]: stack the CPU switches to on an interrupt from ring 3
    uint64_t reserved1;
    uint64_t ist[7]; // extra known-good stacks for selected interrupts
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb_offset;
} __attribute__((packed));

_Static_assert(sizeof(struct tss) == 104, "TSS must be 104 bytes");

struct cpu;
void gdt_init(struct cpu *cpu);   // fills and loads this CPU's GDT and TSS

// Stack this CPU switches to when entering the kernel from user mode (interrupts and syscalls).
void gdt_set_kernel_stack(uint64_t top);