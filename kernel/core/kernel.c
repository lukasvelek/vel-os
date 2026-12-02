#include <stdint.h>
#include <stddef.h>
#include <limine.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/pic.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "drivers/serial.h"
#include "drivers/console.h"
#include "drivers/pit.h"
#include "drivers/keyboard.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/heap.h"

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(4);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_address_request executable_address_request = {
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

// quick checks that the allocators behave; panics with the failing line if not
static void mm_selftest(void)
{
    uint64_t a = pmm_alloc();
    uint64_t b = pmm_alloc();
    kassert(a != b);
    kassert(a % PAGE_SIZE == 0 && b % PAGE_SIZE == 0);
    pmm_free(a);
    pmm_free(b);

    char *x = kmalloc(100);
    char *y = kmalloc(5000); // bigger than one page
    kassert(x != NULL && y != NULL && x != y);
    kassert((uint64_t)x % 16 == 0 && (uint64_t)y % 16 == 0);
    memset(x, 'x', 100);
    memset(y, 'y', 5000);
    kassert(x[99] == 'x' && y[0] == 'y' && y[4999] == 'y');

    kfree(x);
    char *z = kmalloc(50);
    kassert(z == x); // freed block gets reused
    kfree(y);
    kfree(z);

    kprintf("mm self-test passed\n");
}

// Demo thread: prints a few times, sleeping in between, then exits.
static void worker(void *arg)
{
    const char *name = arg;

    for (int i = 1; i <= 5; i++)
    {
        kprintf("[%s %d] ", name, i);
        timer_sleep_ms(300);
    }

    kprintf("[%s done] ", name);
}

// Demo thread: hogs the CPU for 2 seconds. The others keep running only thanks to preemption.
static void busy(void *arg)
{
    (void)arg;
    uint64_t end = timer_ticks() + 200;

    while (timer_ticks() < end)
        ;

    kprintf("[busy done] ");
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

    if (memmap_request.response == NULL || hhdm_request.response == NULL || executable_address_request.response == NULL)
        panic("Limine did not provide memory map / HHDM / kernel address");

    pmm_init(memmap_request.response, hhdm_request.response->offset);
    vmm_init(memmap_request.response, executable_address_request.response);
    kprintf("paging: own page tables loaded, %lu MiB free\n", pmm_free_pages() * PAGE_SIZE / (1024 * 1024));

    mm_selftest();

    sched_init();
    pic_init();
    pit_init(100); // 100 ticks per second

    keyboard_init();
    sti();

    kprintf("interrupts on, sleeping 1 second...");
    timer_sleep_ms(1000);
    kprintf("done (%lu ticks)\n", timer_ticks());

    thread_create("A", worker, "A");
    thread_create("B", worker, "B");
    thread_create("busy", busy, NULL);
    timer_sleep_ms(2500); // let the demo threads finish
    kprintf("\nthreads finished\n");

    kprintf("type something:\n");
    for (;;)
    {
        int c;
        while ((c = keyboard_getchar()) >= 0)
        {
            if (c == '\b')
                kprintf("\b \b");
            else
                kprintf("%c", c);
        }

        wait_for_interrupt(); // the next keyboard or timer IRQ wakes us
    }
}