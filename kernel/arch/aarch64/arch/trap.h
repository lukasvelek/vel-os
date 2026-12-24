#pragma once

#define FRAME_SIZE 288

#ifndef __ASSEMBLER__
#include <stdint.h>
#include <stdbool.h>

// layout must match vectors.S
struct interrupt_frame {
    uint64_t x[31], sp, pc, pstate, esr;
    uint64_t arg0; // x0 as the system call began: its result takes the place, and a restarted one needs it again
};
_Static_assert(sizeof(struct interrupt_frame) == FRAME_SIZE, "update trap.h");

// kernel/arch/x86_64/arch/trap.h's names for what shared code needs of a frame
#define FRAME_PC  pc
#define FRAME_SP  sp
#define FRAME_FP  x[29]
#define FRAME_NR  x[8]
#define FRAME_RET x[0]

void irqchip_init(void);     // BSP only, after acpi_init: the GICv3, from the MADT
void irqchip_init_cpu(void); // every other cpu
bool irq_route_pci(uint32_t gsi, int irq, bool level, bool active_low); // a PCI legacy interrupt line; false if nothing has it
// what the PCI device with this bus/device/function writes, and where, to raise irq
bool irq_msi_available(void);
void irq_msi_message(uint32_t rid, int irq, uint64_t *addr, uint32_t *data);

void trap_init(void); // this cpu's exceptions come to vectors.S

#define IRQ_TIMER      0
#define IRQ_RESCHEDULE 1   // from other cpus
#define IRQ_SERIAL     2
#define IRQ_MSI_FIRST  3   // handed out by irq_alloc()
#define IRQ_COUNT      64

typedef void (*irq_handler_t)(void);
void irq_register(int irq, irq_handler_t handler);
int irq_alloc(irq_handler_t handler); // a free one with handler set, or -1
void irq_send(uint64_t mpidr, uint32_t sgi); // an interrupt for another cpu
#define SGI_RESCHEDULE 0
#define SGI_STOP       1
#endif
