#include <stdint.h>
#include <stdbool.h>
#include "arch/cpu.h"
#include "arch/trap.h"
#include "drivers/keyboard.h"
#include "drivers/tty.h"
#include "drivers/input.h"
#include "core/spinlock.h"
#include "core/kprintf.h"

// The i8042 controller: the PS/2 keyboard and, on its second port, the PS/2 mouse. Both devices' bytes
// come through one data port, and its next interrupt only comes once the last byte was read.

#define KBD_DATA   0x60
#define KBD_STATUS 0x64 // read: status; write: a command to the controller

#define ST_FULL 0x01 // a byte waits in KBD_DATA
#define ST_BUSY 0x02 // the controller hasn't taken our last byte
#define ST_AUX  0x20 // the waiting byte is the mouse's

#define IRQ_KEYBOARD 1
#define IRQ_MOUSE    12

static spinlock_t lock = SPINLOCK_INIT; // the ports and everything below: the two irqs go to different cpus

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

static void keyboard_byte(uint8_t sc)
{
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

static uint8_t packet_size; // 4 with a wheel, else 3

static void mouse_byte(uint8_t b)
{
    static uint8_t p[4], n;
    if (n == 0 && !(b & 0x08)) // always set in a first byte: we lost some, wait for the next packet
        return;
    p[n++] = b;
    if (n < packet_size)
        return;
    n = 0;
    // 9-bit movements, their signs in the first byte; PS/2 counts y upwards and the wheel downwards
    int32_t x = p[1] - (p[0] & 0x10 ? 256 : 0), y = p[2] - (p[0] & 0x20 ? 256 : 0);
    input_mouse(p[0] & 7, false, x, -y, packet_size == 4 ? -(int8_t)p[3] : 0);
}

// For both irqs, whichever device the bytes are from. Bounded, and 0xFF is no controller at all
static void ps2_irq(void)
{
    spin_lock(&lock);
    for (int i = 0; i < 64; i++)
    {
        uint8_t status = inb(KBD_STATUS);
        if (status == 0xFF || !(status & ST_FULL))
            break;
        uint8_t b = inb(KBD_DATA);
        if (!(status & ST_AUX))
            keyboard_byte(b);
        else if (packet_size != 0)
            mouse_byte(b);
    }
    spin_unlock(&lock);
}

void keyboard_poll(void)
{
    uint64_t flags = irq_save();
    ps2_irq();
    irq_restore(flags);
}

#define PS2_TRIES 50000 // port reads, about 1 us each: a mouse has 25 ms to answer

static void ps2_write(uint16_t port, uint8_t b)
{
    for (int i = 0; i < PS2_TRIES && (inb(KBD_STATUS) & ST_BUSY); i++)
        ;
    outb(port, b);
}

// The mouse's next byte, dropping the keyboard's; -1: none came
static int mouse_read(void)
{
    for (int i = 0; i < PS2_TRIES; i++)
    {
        uint8_t status = inb(KBD_STATUS);
        if (!(status & ST_FULL))
            continue;
        uint8_t b = inb(KBD_DATA);
        if (status & ST_AUX)
            return b;
    }
    return -1;
}

static bool mouse_command(uint8_t b)
{
    ps2_write(KBD_STATUS, 0xD4); // the next byte is for the mouse
    ps2_write(KBD_DATA, b);
    for (int i = 0; i < 16; i++) // movements from before may come first
    {
        int r = mouse_read();
        if (r == 0xFA)
            return true;
        if (r < 0 || r == 0xFE)
            return false;
    }
    return false;
}

// shortcut: only a mouse that is there at boot, and touchpads as plain mice (M33a)
static void mouse_init(void)
{
    ps2_write(KBD_STATUS, 0xA8); // second port on
    // The configuration: both interrupts, both ports on, scancodes translated to set 1. Not the firmware's
    // with a bit added: a key pressed while OVMF starts leaves that one without the translation
    ps2_write(KBD_STATUS, 0x60);
    ps2_write(KBD_DATA, 0x47);

    if (!mouse_command(0xF6)) // defaults, and no reports for now
        return;
    // these three sample rates in a row turn a wheel mouse's fourth byte on; its id is then 3
    static const uint8_t knock[] = { 0xF3, 200, 0xF3, 100, 0xF3, 80, 0xF2 };
    bool ok = true;
    for (uint32_t i = 0; i < sizeof(knock) && ok; i++)
        ok = mouse_command(knock[i]);
    uint8_t size = ok && mouse_read() == 3 ? 4 : 3;
    if (!mouse_command(0xF4)) // reports on
        return;
    packet_size = size;
    irq_register(IRQ_MOUSE, ps2_irq);
    kprintf("ps2: mouse%s\n", size == 4 ? " with a wheel" : "");
}

void keyboard_init(void)
{
    // throw away bytes left over from the firmware; bounded, since with no controller
    // (i8042=off, many UEFI PCs) the status port reads 0xFF forever
    for (int i = 0; i < 64 && (inb(KBD_STATUS) & ST_FULL); i++)
        inb(KBD_DATA);

    if (inb(KBD_STATUS) != 0xFF)
        mouse_init();
    irq_register(IRQ_KEYBOARD, ps2_irq);
    keyboard_poll(); // a byte from before the irqs were routed would hold up all later ones
}
