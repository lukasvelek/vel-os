#include <stdint.h>
#include "arch/x86_64/pic.h"
#include "arch/x86_64/cpu.h"

#define PIC1_CMD   0x20
#define PIC1_DATA  0x21
#define PIC2_CMD   0xA0
#define PIC2_DATA   0xA1
#define PIC_EOI    0x20

void pic_init(void)
{
    outb(PIC1_CMD, 0x11); io_wait(); // ICW1: start initialization, ICW4 follows
    outb(PIC2_CMD, 0x11); io_wait();
    outb(PIC1_DATA, IRQ_BASE);     io_wait(); // ICW2: move IRQs off the CPU exception vectors
    outb(PIC2_DATA, IRQ_BASE + 8); io_wait();
    outb(PIC1_DATA, 0x04); io_wait(); // ICW3: slave PIC sits on master's IRQ 2
    outb(PIC2_DATA, 0x02); io_wait();
    outb(PIC1_DATA, 0x01); io_wait(); // ICW4: 8086 mode
    outb(PIC2_DATA, 0x01); io_wait();

    // mask everything except the cascade line; drivers unmask their own IRQ
    outb(PIC1_DATA, 0xFB);
    outb(PIC2_DATA, 0xFF);
}

void pic_unmask(int irq)
{
    uint16_t port = irq < 8 ? PIC1_DATA : PIC2_DATA;
    outb(port, inb(port) & ~(1 << irq % 8));
}

void pic_eoi(int irq)
{
    if (irq >= 8)
        outb(PIC2_CMD, PIC_EOI);

    outb(PIC1_CMD, PIC_EOI);
}

bool pic_is_spurious(int irq)
{
    if (irq != 7 && irq != 15)
        return false;

    uint16_t cmd = irq == 7 ? PIC1_CMD : PIC2_CMD;
    outb(cmd, 0x0B); // next read return the in-service register
    if (inb(cmd) & 0x80)
        return false;

    if (irq == 15)
        outb(PIC1_CMD, PIC_EOI);

    return true;
}