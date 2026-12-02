#include <stdint.h>
#include "arch/x86_64/pic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"

#define PIC1_CMD   0x20
#define PIC1_DATA  0x21
#define PIC2_CMD   0xA0
#define PIC2_DATA  0xA1

void pic_disable(void)
{
    // Remap first: even masked, a PIC can raise a spurious IRQ 7/15, and at the
    // power-on vectors 8-15 that would look like a CPU exception.
    outb(PIC1_CMD, 0x11); io_wait(); // ICW1: start initialization, ICW4 follows
    outb(PIC2_CMD, 0x11); io_wait();
    outb(PIC1_DATA, IRQ_BASE);     io_wait(); // ICW2: vector offsets
    outb(PIC2_DATA, IRQ_BASE + 8); io_wait();
    outb(PIC1_DATA, 0x04); io_wait(); // ICW3: slave PIC sits on master's IRQ 2
    outb(PIC2_DATA, 0x02); io_wait();
    outb(PIC1_DATA, 0x01); io_wait(); // ICW4: 8086 mode
    outb(PIC2_DATA, 0x01); io_wait();

    outb(PIC1_DATA, 0xFF); // mask everything
    outb(PIC2_DATA, 0xFF);
}