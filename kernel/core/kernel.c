#include <stdint.h>
#include <stddef.h>
#include <limine.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/smp.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "core/process.h"
#include "drivers/serial.h"
#include "drivers/console.h"
#include "drivers/timer.h"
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

__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_mp_request mp_request = {
    .id = LIMINE_MP_REQUEST_ID,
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

static volatile uint64_t cpus_seen; // bit n set: cpu n ran a busy_thread

static void busy_thread(void *arg)
{
    (void)arg;
    uint64_t end = timer_ticks() + 20; // 200ms of work, so every cpu gets to pick some up

    while (timer_ticks() < end)
        __atomic_fetch_or(&cpus_seen, 1ULL << this_cpu()->id, __ATOMIC_RELAXED);
}

// built-in user programs from user/programs.S
extern const char hello_start[], hello_end[], evil_start[], evil_end[];

void kmain(void)
{
    cpu_init_bsp(); // before anything else: locks (and so kprintf/panic) need this_cpu()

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
    
    idt_init();
    kprintf("GDT and IDT loaded\n");

    if (memmap_request.response == NULL || hhdm_request.response == NULL || executable_address_request.response == NULL)
        panic("Limine did not provide memory map / HHDM / kernel address");

    pmm_init(memmap_request.response, hhdm_request.response->offset);
    vmm_init(memmap_request.response, executable_address_request.response);
    kprintf("paging: own page tables loaded, %lu MiB free\n", pmm_free_pages() * PAGE_SIZE / (1024 * 1024));

    mm_selftest();

    sched_init();
    
    if (rsdp_request.response == NULL)
        panic("Limine did not provide the ACPI RSDP");

    uint64_t rsdp = (uint64_t)rsdp_request.response->address;

    if (rsdp >= hhdm_offset)
        rsdp -= hhdm_offset; // limine versions differ on whether this is physical or in the hhdm

    apic_init(rsdp);
    timer_init(100); // 100 ticks per second

    keyboard_init();
    sti();

    kprintf("interrupts on, sleeping 1 second...");
    timer_sleep_ms(1000);
    kprintf("done (%lu ticks)\n", timer_ticks());

    syscall_init();

    uint32_t cpu_count = smp_init(mp_request.response);
    for (uint32_t i = 0; i < 2 * cpu_count; i++)
        thread_create("busy", busy_thread, NULL, 0);

    timer_sleep_ms(1000);
    kassert(__builtin_popcountll(cpus_seen) == (int)cpu_count);
    kprintf("smp test passed: threads ran on all %u cpus\n", cpu_count);

    // Run the user programs twice. If exited processes give back all their memory,
    // the free page count after both rounds is the same.
    uint64_t free_after[2];
    for (int round = 0; round < 2; round++) {
        process_spawn("hello", hello_start, hello_end - hello_start);
        process_spawn("evil", evil_start, evil_end - evil_start);
        timer_sleep_ms(2000);
        free_after[round] = pmm_free_pages();
    }
    kassert(free_after[0] == free_after[1]);
    kprintf("user mode test passed\n");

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