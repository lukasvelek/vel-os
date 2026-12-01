#include <stdint.h>
#include <stddef.h>
#include <limine.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "core/kprintf.h"
#include "drivers/serial.h"
#include "drivers/console.h"

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(4);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

void *memcpy(void *restrict dest, const void *restrict src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;

    for (size_t i = 0; i < n; i++) d[i] = s[i];

    return dest;
}

void *memset(void *s, int c, size_t n)
{
    uint8_t *p = s;

    for(size_t i = 0; i < n; i++) p[i] = (uint8_t)c;

    return s;
}

void *memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;

    if (s > d)
    {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    }
    else if (s < d)
    {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }

    return dest;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *p = a, *q = b;

    for (size_t i = 0; i < n; i++)
    {
        if (p[i] != q[i]) return p[i] < q[i] ? -1 : 1;
    }

    return 0;
}

void kmain(void)
{
    serial_init(); // first, so we can report problems even without a screen

    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision))
        panic("Limine base revision not supported");

    if (framebuffer_request.response == NULL
        || framebuffer_request.response->framebuffer_count < 1)
        panic("No framebuffer");

    struct limine_framebuffer *fb = framebuffer_request.response->framebuffers[0];
    console_init(fb);

    kprintf("velOS booting\n");
    kprintf("framebuffer: %lux%lu, %u bpp, at %p\n",
            fb->width, fb->height, (unsigned)fb->bpp, fb->address);
    
    gdt_init();
    idt_init();
    kprintf("GDT and IDT loaded\n");

    panic("End of kmain (this is expected)");
}