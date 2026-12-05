#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "drivers/keyboard.h"
#include "drivers/tty.h"
#include "drivers/input.h"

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
#define SC_CTRL   0x1D // left ctrl; right ctrl is the same code after 0xE0

static bool shift, ctrl;
static bool extended; // previous byte was the 0xE0 prefix

static void keyboard_irq(void)
{
    uint8_t sc = inb(KBD_DATA);

    if (input_active())
    {
        input_key_set1(sc);
        return;
    }

    if (sc == 0xE0)
    {
        extended = true;
        return;
    }

    bool was_extended = extended;
    extended = false;

    bool released = sc & 0x80;
    sc &= 0x7F;

    if (sc == SC_CTRL)
    {
        ctrl = !released;
        return;
    }
    if (was_extended)
        return; // shortcut: arrows, alt etc. ignored; handle when the shell needs them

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
    if (ctrl && c >= 'a' && c <= 'z')
        c &= 0x1F; // Ctrl-C is 3, Ctrl-D is 4, ...

    tty_input(&console_tty, &c, 1);
}

void keyboard_init(void)
{
    // throw away bytes left over from the firmware; bounded, since with no controller
    // (i8042=off, many UEFI PCs) the status port reads 0xFF forever
    for (int i = 0; i < 64 && (inb(KBD_STATUS) & 1); i++)
        inb(KBD_DATA);

    irq_register(1, keyboard_irq);
}
