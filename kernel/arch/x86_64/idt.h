#pragma once
#include <stdint.h>

// layout must match the push order in isr.S (last pushed = first field)
struct interrupt_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss; // pushed by the CPU
};

void idt_init(void);

typedef void (*irq_handler_t)(void);
void irq_register(int irq, irq_handler_t handler); // also unmasks the IRQ