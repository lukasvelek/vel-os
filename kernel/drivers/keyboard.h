#pragma once

void keyboard_init(void); // typed keys go to the tty (drivers/tty.h); x86_64: also the PS/2 mouse, to /dev/input
void keyboard_poll(void); // x86_64: takes what waits in the PS/2 controller, after its irqs were masked
