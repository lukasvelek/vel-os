#pragma once
#include <stdint.h>

#define GDT_KERNEL_CODE 0x08
#define GDT_KERNEL_DATA 0x10
#define GDT_USER_DATA 0x18 // user data before user code; sysret added later expects that
#define GDT_USER_CODE 0x20
#define GDT_TSS 0x28

void gdt_init(void);

// stack the cpu switches to when entering the kernel from user mode (interrupts and syscalls)
extern uint64_t kernel_stack_top;
void gdt_set_kernel_stack(uint64_t top);