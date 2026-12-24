#include <stdint.h>
#include "arch/cpu.h"
#include "arch/gdt.h"
#include "core/syscall.h"

#define MSR_EFER    0xC0000080
#define MSR_STAR    0xC0000081
#define MSR_LSTAR   0xC0000082
#define MSR_CSTAR   0xC0000083
#define MSR_SFMASK  0xC0000084

void syscall_entry(void); // usermode.S
void syscall_entry32(void); // usermode.S

void syscall_init(void)
{
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1); // sce: enable syscall/sysret
    // syscall loads cs = 0x08, ss = 0x10. We return with iretq, so the sysret half
    // (user selectors) is only filled in for completeness.
    wrmsr(MSR_STAR, ((uint64_t)(GDT_USER_DATA - 8) << 48) | ((uint64_t)GDT_KERNEL_CODE << 32));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_CSTAR, (uint64_t)syscall_entry32); // 32-bit code on an AMD processor: it must not land at address 0
    wrmsr(MSR_SFMASK, 0x40700); // clear tf, if, df and ac on entry (a user's ac would turn SMAP off)
}
