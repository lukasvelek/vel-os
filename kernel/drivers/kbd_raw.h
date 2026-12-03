#pragma once
#include <stdint.h>
#include <stdbool.h>

// /dev/kbd: raw key events for programs that need key releases (games). Bytes are scancode
// set 1: 0xE0 before an extended key, bit 7 set on release. While it is open, keys skip the tty.
bool kbd_raw_active(void);
void kbd_raw_open(void);
void kbd_raw_close(void);
void kbd_raw_push(uint8_t b);                        // from keyboard IRQs (interrupts off)
int64_t kbd_raw_read(void *buf, uint64_t len);  // never blocks; 0 when empty
