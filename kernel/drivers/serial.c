#include "drivers/serial.h"
#include "arch/x86_64/cpu.h"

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