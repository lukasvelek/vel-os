#pragma once
#include <stdint.h>

// layout must match the push order in isr.S (last pushed = first field)
struct interrupt_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss; // pushed by the CPU
};

void idt_init(void); // fills the IDT (shared by all CPUs) and loads it
void idt_load(void); // loads it on another CPU

#define IRQ_BASE        32   // irq n arrives as vector irq_base + n
#define IRQ_LAPIC_TIMER 16   // irqs 0-15 are the isa irqs (through the ioapic), 16 is the local apic timer
#define IRQ_RESCHEDULE  17   // IPIs from other cpus
#define IRQ_TLB_FLUSH   18
#define IRQ_MSI_FIRST   19   // 19-50: handed out by irq_alloc() for MSI/MSI-X
#define IRQ_COUNT       51
#define SPURIOUS_VECTOR 0xFF // the local apic's; needs no eoi

// shortcut: handlers get no argument, so a driver with several devices looks them up by irq; add a void * when one needs it
typedef void (*irq_handler_t)(void);
void irq_register(int irq, irq_handler_t handler); // also routes isa irqs through the ioapic
int irq_alloc(irq_handler_t handler);              // a free MSI irq with handler set, or -1