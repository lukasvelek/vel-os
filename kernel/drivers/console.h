#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <limine.h>

void console_init(struct limine_framebuffer *fb);
void console_write(const char *buf, size_t len); // kprintf's; text written while paused shows at the end of the pause
struct limine_framebuffer *console_framebuffer(void); // the screen it draws on
// Starts (true) or ends one pause: while any is on, a program owns the screen (/dev/fb0 is open)
// and the console doesn't draw.
void console_pause(bool pause);
// A panic draws the console over what a program had of the screen (a pause that never ends), and
// screen_panic_flush then gets it to the host's display (virtio-gpu) at once: the flush thread has
// been stopped with the other cpus. Both only from panic().
void console_panic(void);
void screen_panic_flush(void);

// Rows [y0, y1) of the screen changed (virtio_gpu.c sends them to the host; nothing without one).
// Any context.
void screen_changed(uint32_t y0, uint32_t y1);
