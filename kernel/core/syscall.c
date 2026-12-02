#include <stdint.h>
#include "core/syscall.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "mm/vmm.h"

#define MSR_EFER    0xC0000080
#define MSR_STAR    0xC0000081
#define MSR_LSTAR   0xC0000082
#define MSR_SFMASK  0xC0000084

void syscall_entry(void); // usermode.S

void syscall_init(void)
{
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1); // sce: enable syscall/sysret
    // syscall loads cs = 0x08, ss = 0x10
    // sysret loads ss = base + 8 = 0x18 and cs = base + 16 = 0x20 (both with ring 3), base = 0x10
    wrmsr(MSR_STAR, ((uint64_t)(GDT_USER_DATA - 8) << 48) | ((uint64_t)GDT_KERNEL_CODE << 32));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_SFMASK, 0x700); // clear tf, if and df on entry
}

static uint64_t sys_write(uint64_t buf, uint64_t len)
{
    // never trust a pointer from user space
    if (!vmm_user_readable(buf, len))
        return (uint64_t)-1;

    const char *src = (const char *)buf;
    char chunk[129];

    for (uint64_t done = 0; done < len; )
    {
        uint64_t n = len - done < 128 ? len - done : 128;
        
        memcpy(chunk, src + done, n);
        chunk[n] = '\0';

        kprintf("%s", chunk);

        done += n;
    }

    return len;
}

// called from syscall_entry with interrupts enabled
uint64_t syscall_dispatch(uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t number)
{
    (void)arg3;

    switch (number)
    {
        case SYS_EXIT:
            kprintf("[%s exited with code %lu]\n", thread_current_name(), arg1);
            thread_exit();
        case SYS_WRITE:
            return sys_write(arg1, arg2);
        case SYS_SLEEP_MS:
            timer_sleep_ms(arg1);
            return 0;
        default:
            return (uint64_t)-1;
    }
}