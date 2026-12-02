#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "drivers/keyboard.h"
#include "core/spinlock.h"

#define KBD_DATA   0x60
#define KBD_STATUS 0x64

// scancode set 1, us layout; 0 = key without character
static const char normal[] = {
    0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
    '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
    0, 'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    0, '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,
    '*', 0, ' ',
};

static const char shifted[] = {
    0, 27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
    '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
    0, 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
    0, '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,
    '*', 0, ' ',
};

_Static_assert(sizeof(normal) == sizeof(shifted), "layout tables must match");

#define SC_LSHIFT 0x2A
#define SC_RSHIFT 0x36

static bool shift;
static bool extended; // previous byte was the 0xE0 prefix

// ring buffer: the IRQ handler writes, keyboard_getchar reads
// uint8_t indices wrap at 256, wich is exactly the buffer size
static volatile char buffer[256];
static volatile uint8_t head, tail;

static void keyboard_irq(void)
{
    uint8_t sc = inb(KBD_DATA);

    if (sc == 0xE0)
    {
        extended = true;
        return;
    }

    bool was_extended = extended;
    extended = false;

    if (was_extended)
        return; // shortcut: arrows, right ctrl, alt etc. ignored; handle when the shell needs them

    bool released = sc & 0x80;
    sc &= 0x7F;

    if (sc == SC_LSHIFT || sc == SC_RSHIFT)
    {
        shift = !released;
        return;
    }
    if (released || sc >= sizeof(normal))
        return;

    char c = shift ? shifted[sc] : normal[sc];
    if (c == 0)
        return;
    if ((uint8_t)(head + 1) == tail)
        return; // buffer full, drop the key

    buffer[head] = c;
    head = head + 1;
}

void keyboard_init(void)
{
    while (inb(KBD_STATUS) & 1) // throw away bytes left over from the firmware
        inb(KBD_DATA);

    irq_register(1, keyboard_irq);
}

// Only the IRQ handler writes head, so readers only need to agree among themselves on tail.
static spinlock_t reader_lock = SPINLOCK_INIT;

int keyboard_getchar(void)
{
    uint64_t flags = spin_lock_irqsave(&reader_lock);
    int c = -1;

    if (tail != head)
    {
        c = (unsigned char)buffer[tail];
        tail = tail + 1;
    }

    spin_unlock_irqrestore(&reader_lock, flags);
    return c;
}