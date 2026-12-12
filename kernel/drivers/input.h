#pragma once
#include <stdint.h>
#include <stdbool.h>

// /dev/input: every keyboard's and mouse's events as Linux's struct input_event (struct
// sys_input_event in syscall.h): EV_KEY with Linux key codes (and BTN_LEFT/RIGHT/MIDDLE), EV_REL
// with REL_X/REL_Y/REL_WHEEL or EV_ABS with ABS_X/ABS_Y, each group closed by EV_SYN. While it is open, keys skip the tty.
bool input_active(void);
void input_open(void);
void input_close(void);
// from keyboard and mouse IRQs (interrupts off)
void input_key_set1(uint8_t b);                          // a scancode set 1 byte (0xE0 prefix, bit 7 release)
// a mouse report: buttons bits 0-2 left, right, middle; x, y how far (relative) or where on the
// screen in pixels (absolute: tablets); wheel: notches, positive up (0: none)
void input_mouse(uint8_t buttons, bool absolute, int32_t x, int32_t y, int32_t wheel);
bool input_pending(void); // an event is waiting (for poll)
int64_t input_read(void *buf, uint64_t len); // whole events only; never blocks, 0 when empty
int64_t input_inject(const void *buf, uint64_t len); // /dev/input write (M32c): synthetic events from the device's owner
