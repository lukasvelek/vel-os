#include <stdint.h>
#include <stdbool.h>
#include "core/kprintf.h"
#include "core/spinlock.h"
#include "drivers/serial.h"
#include "drivers/console.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/smp.h"

static spinlock_t print_lock = SPINLOCK_INIT; // also protects buf and len
static char buf[256];
static size_t len;

static void flush(void)
{
    serial_write(buf, len);
    console_write(buf, len);
    len = 0;
}

static void put(char c)
{
    if (len == sizeof(buf))
        flush();

    buf[len++] = c;
}

static void put_str(const char *s)
{
    if (s == NULL)
        s = "(null)";
    
    while (*s)
        put(*s++);
}

static void put_uint(uint64_t value, unsigned base, int width)
{
    char digits[20];
    int n = 0;

    do
    {
        digits[n++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value != 0);

    for (int i = n; i < width; i++)
        put('0');
    while (n > 0)
        put(digits[--n]);
}

// Supports %s %c %d %i %u %x %p %%, the l modifier (%ld, %lu, %lx) and a zero-padded width for
// numbers (%02x, %08lx).
void vkprintf(const char *fmt, va_list args)
{
    uint64_t flags = spin_lock_irqsave(&print_lock);

    for(; *fmt; fmt++)
    {
        if(*fmt != '%')
        {
            put(*fmt);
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
            case 's': put_str(va_arg(args, const char *)); break;
            case 'c': put((char)va_arg(args, int)); break;
            case 'd':
            case 'i': {
                int64_t v = is_long ? va_arg(args, long) : va_arg(args, int);

                if(v < 0)
                {
                    put('-');
                    put_uint((uint64_t)0 - (uint64_t)v, 10, width);
                }
                else
                {
                    put_uint((uint64_t)v, 10, width);
                }

                break;
            }
            case 'u': put_uint(is_long ? va_arg(args, unsigned long) : va_arg(args, unsigned), 10, width); break;
            case 'x': put_uint(is_long ? va_arg(args, unsigned long) : va_arg(args, unsigned), 16, width); break;
            case 'p': put_str("0x"); put_uint((uintptr_t)va_arg(args, void *), 16, 0); break;
            case '%': put('%'); break;
            case '\0': put('%'); fmt--; break;
            default: put('%'); put(*fmt); break;
        }
    }
    
    flush();
    spin_unlock_irqrestore(&print_lock, flags);
}

void kprintf(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vkprintf(fmt, args);
    va_end(args);
}

void panic(const char *fmt, ...)
{
    va_list args;

    cli();
    if (!smp_stop_others())
        halt();                                 // another cpu got here first and stops us

    // a stopped cpu may have been in the middle of printing; we're the only one left
    print_lock = (spinlock_t)SPINLOCK_INIT;
    len = 0;

    va_start(args, fmt);
    kprintf("\n*** KERNEL PANIC: ");
    vkprintf(fmt, args);
    kprintf(" ***\n");
    va_end(args);

    if (panic_exits_qemu)
        qemu_exit(false);

    halt();
}
bool panic_exits_qemu;

void qemu_exit(bool pass)
{
    outb(0xF4, pass ? 0 : 1); // QEMU exits with (value << 1) | 1
    halt();                   // not under QEMU's test setup: just stop
}
