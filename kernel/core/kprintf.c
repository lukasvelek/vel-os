#include <stdint.h>
#include <stdbool.h>
#include "core/kprintf.h"
#include "core/kcov.h"
#include "core/spinlock.h"
#include "drivers/serial.h"
#include "drivers/console.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/acpi.h"

static spinlock_t print_lock = SPINLOCK_INIT_LEVEL(LOCK_LEAF); // also protects console_buf

// where formatted text goes: kprintf's buffer (flushed to serial and the screen when full), or
// ksnprintf's (cut at its size, but counted on)
struct sink {
    char *buf;
    size_t len, size;
    bool console;
};

static char console_buf[256];

// M37f: the last 64 KiB printed, for /dev/kmsg (protected by print_lock)
#define KLOG_SIZE 65536
static char klog[KLOG_SIZE];
static uint64_t klog_total; // bytes ever printed: the ring holds the last KLOG_SIZE of them

static void flush(struct sink *s)
{
    for (size_t i = 0; i < s->len; i++)
        klog[klog_total++ % KLOG_SIZE] = s->buf[i];
    serial_write(s->buf, s->len);
    console_write(s->buf, s->len);
    s->len = 0;
}

static void put(struct sink *s, char c)
{
    if (s->console && s->len == s->size)
        flush(s);
    if (s->len < s->size)
        s->buf[s->len] = c;
    s->len++;
}

static void put_str(struct sink *s, const char *str)
{
    if (str == NULL)
        str = "(null)";

    while (*str)
        put(s, *str++);
}

static void put_uint(struct sink *s, uint64_t value, unsigned base, int width)
{
    char digits[20];
    int n = 0;

    do
    {
        digits[n++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value != 0);

    for (int i = n; i < width; i++)
        put(s, '0');
    while (n > 0)
        put(s, digits[--n]);
}

// Supports %s %c %d %i %u %x %p %%, the l modifier (%ld, %lu, %lx) and a zero-padded width for
// numbers (%02x, %08lx).
static void format(struct sink *s, const char *fmt, va_list args)
{
    for(; *fmt; fmt++)
    {
        if(*fmt != '%')
        {
            put(s, *fmt);
            continue;
        }

        fmt++;

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');

        bool is_long = false;
        if(*fmt == 'l')
        {
            is_long = true;
            fmt++;
        }

        switch(*fmt)
        {
            case 's': put_str(s, va_arg(args, const char *)); break;
            case 'c': put(s, (char)va_arg(args, int)); break;
            case 'd':
            case 'i': {
                int64_t v = is_long ? va_arg(args, long) : va_arg(args, int);

                if(v < 0)
                {
                    put(s, '-');
                    put_uint(s, (uint64_t)0 - (uint64_t)v, 10, width);
                }
                else
                {
                    put_uint(s, (uint64_t)v, 10, width);
                }

                break;
            }
            case 'u': put_uint(s, is_long ? va_arg(args, unsigned long) : va_arg(args, unsigned), 10, width); break;
            case 'x': put_uint(s, is_long ? va_arg(args, unsigned long) : va_arg(args, unsigned), 16, width); break;
            case 'p': put_str(s, "0x"); put_uint(s, (uintptr_t)va_arg(args, void *), 16, 0); break;
            case '%': put(s, '%'); break;
            case '\0': put(s, '%'); fmt--; break;
            default: put(s, '%'); put(s, *fmt); break;
        }
    }
}

void vkprintf(const char *fmt, va_list args)
{
    uint64_t flags = spin_lock_irqsave(&print_lock);
    struct sink s = { .buf = console_buf, .size = sizeof(console_buf), .console = true };
    format(&s, fmt, args);
    flush(&s);
    spin_unlock_irqrestore(&print_lock, flags);
}

size_t klog_copy(char *out, uint64_t *off, size_t len)
{
    uint64_t flags = spin_lock_irqsave(&print_lock);
    uint64_t start = klog_total > KLOG_SIZE ? klog_total - KLOG_SIZE : 0;
    if (*off < start)
        *off = start; // what the reader had not read yet has been written over: from the oldest kept
    size_t n = *off >= klog_total ? 0 : len < klog_total - *off ? len : klog_total - *off;
    for (size_t i = 0; i < n; i++)
        out[i] = klog[(*off + i) % KLOG_SIZE];
    *off += n;
    spin_unlock_irqrestore(&print_lock, flags);
    return n;
}

void kprintf(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vkprintf(fmt, args);
    va_end(args);
}

size_t ksnprintf(char *buf, size_t size, const char *fmt, ...)
{
    struct sink s = { .buf = buf, .size = size > 0 ? size - 1 : 0 };
    va_list args;
    va_start(args, fmt);
    format(&s, fmt, args);
    va_end(args);
    if (size > 0)
        buf[s.len < s.size ? s.len : s.size] = '\0';
    return s.len;
}

void panic(const char *fmt, ...)
{
    va_list args;

    cli();
    if (!smp_stop_others())
        halt();                                 // another cpu got here first and stops us

    // a stopped cpu may have been in the middle of printing; we're the only one left
    lock_checks_off = true; // and whatever this cpu holds, the message must get out
    print_lock = (spinlock_t)SPINLOCK_INIT_LEVEL(LOCK_LEAF);
    // (each kprintf starts its buffer afresh, so nothing half-printed is left to reset)

    console_panic(); // a program may have the screen (wm): the message goes over it
    va_start(args, fmt);
    kprintf("\n*** KERNEL PANIC: ");
    vkprintf(fmt, args);
    kprintf(" ***\n");
    va_end(args);
    symbols_backtrace((uint64_t)__builtin_frame_address(0));
#ifdef KCOV
    kprintf("fuzz: the program was (fuzz -r): %s\n", kcov_program());
#endif
    screen_panic_flush();

    if (panic_reboot_secs > 0) // M36d: `panic=N` on the kernel command line: look at the message for N seconds, then restart
    {
        // shortcut: a counted loop, about a second per 300 million turns on a 3 GHz cpu; the timer is off in a panic
        for (volatile uint64_t i = 0; i < (uint64_t)panic_reboot_secs * 300000000ULL; i++)
            ;
        acpi_reboot();
    }

    if (panic_exits_qemu)
        qemu_exit(false);

    halt();
}
bool panic_exits_qemu;
int panic_reboot_secs;

void qemu_exit(bool pass)
{
    outb(0xF4, pass ? 0 : 1); // QEMU exits with (value << 1) | 1
    halt();                   // not under QEMU's test setup: just stop
}
