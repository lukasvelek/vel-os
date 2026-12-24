#pragma once
#include <stdint.h>
#include <stdbool.h>

// layout must match the push order in isr.S (last pushed = first field)
struct interrupt_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss; // pushed by the CPU
};

// what shared code calls the registers it needs of a frame (kernel/arch/aarch64/arch/trap.h has the same names)
#define FRAME_PC  rip
#define FRAME_SP  rsp
#define FRAME_FP  rbp
#define FRAME_NR  rax // a system call's number ...
#define FRAME_RET rax // ... and its result

// The interrupt controller. irqchip_init: BSP only, after acpi_init
void irqchip_init(void);
bool irq_route_pci(uint32_t gsi, int irq, bool level, bool active_low); // a PCI legacy interrupt line; false if nothing has it
static inline bool irq_msi_available(void) { return true; }
// what the PCI device with this bus/device/function writes, and where, to raise irq
void irq_msi_message(uint32_t rid, int irq, uint64_t *addr, uint32_t *data);

void trap_init(void); // fills the IDT (shared by all CPUs) and loads it
void idt_load(void); // loads it on another CPU

#define IRQ_BASE        32   // irq n arrives as vector irq_base + n
#define IRQ_TIMER 16   // irqs 0-15 are the isa irqs (through the ioapic), 16 is the local apic timer
#define IRQ_RESCHEDULE  17   // IPIs from other cpus
#define IRQ_TLB_FLUSH   18
#define IRQ_MSI_FIRST   19   // 19-50: handed out by irq_alloc() for MSI/MSI-X
#define IRQ_COUNT       51
#define SPURIOUS_VECTOR 0xFF // the local apic's; needs no eoi

// shortcut: handlers get no argument, so a driver with several devices looks them up by irq; add a void * when one needs it
typedef void (*irq_handler_t)(void);
void irq_register(int irq, irq_handler_t handler); // also routes isa irqs through the ioapic
int irq_alloc(irq_handler_t handler);              // a free MSI irq with handler set, or -1