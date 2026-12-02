#pragma once
#include <stdint.h>

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

__attribute__((noreturn)) static inline void halt(void)
{
    for (;;) __asm__ volatile ("cli; hlt");
}

static inline void sti(void)
{
    __asm__ volatile ("sti");
}


// sleeps until the next interrupt
static inline void wait_for_interrupt(void)
{
    __asm__ volatile ("hlt");
}

// a write to unused port 0x80 takes long enough for old hardware like the PIC to settle
static inline void io_wait(void)
{
    outb(0x80, 0);
}