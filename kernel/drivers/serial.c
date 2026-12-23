#include "drivers/serial.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "drivers/tty.h"

#define COM1 0x3F8

void serial_init(void)
{
    outb(COM1 + 1, 0x00); // disable interrupts
    outb(COM1 + 3, 0x80); // enable DLAB to set the baud rate divisor
    outb(COM1 + 0, 0x03); // divisor 3 = 38400 baud (low byte)
    outb(COM1 + 1, 0x00); //                        (high byte)
    outb(COM1 + 3, 0x03); // 8 bits, no parity, one stop bit
    outb(COM1 + 2, 0xC7); // enable and clear FIFOs
    outb(COM1 + 4, 0x0B); // DTR, RTS, OUT2
}

static void serial_putc(char c)
{
    while((inb(COM1 + 5) & 0x20) == 00) // waits until the transmit buffer is empty
        ;

    outb(COM1, (uint8_t)c);
}

void serial_write(const char *buf, size_t len)
{
    for(size_t i = 0; i < len; i++)
    {
        if(buf[i] == '\n')
            serial_putc('\r');
            
        serial_putc(buf[i]);
    }
}

static void serial_irq(void)
{
    for (int i = 0; i < 64 && (inb(COM1 + 5) & 1); i++) // bounded, for a port that isn't there and reads all ones
    {
        char c = (char)inb(COM1);
        tty_input(&console_tty, c == '\r' ? "\n" : c == 0x7F ? "\b" : &c, 1);
    }
}

void serial_input_init(void)
{
    if (inb(COM1 + 5) == 0xFF)
        return; // no serial port
    irq_register(4, serial_irq);
    outb(COM1 + 1, 0x01); // interrupt when a byte arrives
}
