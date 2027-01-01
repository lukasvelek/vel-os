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
// The boot shows a logo in place of the console's text, unless the kernel command line has "text" or a test.
// console_details takes it away and shows the text (Esc, or somebody reads what is typed at the console: a
// question was printed); false if it was gone already. console_drawn: a program has drawn over it.
bool console_details(void);
void console_drawn(void);
// A panic draws the console over what a program had of the screen (a pause that never ends), and
// screen_panic_flush then gets it to the host's display (virtio-gpu) at once: the flush thread has
// been stopped with the other cpus. Both only from panic().
void console_panic(void);
void screen_panic_flush(void);

// Rows [y0, y1) of the screen changed (virtio_gpu.c sends them to the host; nothing without one).
// Any context.
void screen_changed(uint32_t y0, uint32_t y1);

// virtio-gpu only (M28e); 0, or a negative errno (-ENODEV: there is no virtio-gpu)
// Shows width x height pixels of the top left of the screen (not bigger than the boot mode: the console
// and /dev/fb0 keep the boot framebuffer's memory). With wait false it is only asked for.
int screen_set_mode(uint32_t width, uint32_t height, bool wait);
void screen_visible(uint32_t *width, uint32_t *height); // what is shown now (the boot mode without a virtio-gpu)
// The pointer as the host draws it: a 64x64 image (0xAARRGGBB, straight alpha) with its hot spot, and
// where the hot spot is (visible false hides it). The image is sent by the flush thread within 16 ms.
int screen_cursor_image(int32_t hot_x, int32_t hot_y, const uint32_t *pixels);
int screen_cursor_move(int32_t x, int32_t y, bool visible);
#define CURSOR_SIZE 64
