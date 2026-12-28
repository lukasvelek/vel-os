#include <stdint.h>
#include <stdbool.h>
#include "arch/fpu.h"

#define CR0_MP (1ULL << 1)
#define CR0_EM (1ULL << 2)
#define CR0_TS (1ULL << 3)
#define CR0_NE (1ULL << 5) // x87 errors as exceptions; without it they come as an interrupt nobody takes
#define CR4_OSFXSR     (1ULL << 9)
#define CR4_OSXMMEXCPT (1ULL << 10)
#define MXCSR_OFFSET      24
#define MXCSR_MASK_OFFSET 28

struct fpu_state fpu_default;
static uint32_t mxcsr_mask = 0xFFBF; // used if the cpu reports 0

void fpu_init_cpu(void)
{
    uint64_t cr0, cr4;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    cr0 = (cr0 & ~(CR0_EM | CR0_TS)) | CR0_MP | CR0_NE;
    cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT;
    __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0));
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4));

    uint32_t mxcsr = 0x1F80; // all exceptions masked, round to nearest
    __asm__ volatile ("fninit; ldmxcsr %0" : : "m"(mxcsr));

    static bool done; // the bsp runs this first, before the other cpus start
    if (done)
        return;
    done = true;
    fpu_save(&fpu_default);
    __builtin_memset(&fpu_default.bytes[32], 0, FPU_STATE_SIZE - 32); // fninit leaves in the registers what the firmware had there
    uint32_t mask = *(uint32_t *)&fpu_default.bytes[MXCSR_MASK_OFFSET];
    if (mask != 0)
        mxcsr_mask = mask;
}

void fpu_sanitize(struct fpu_state *s)
{
    *(uint32_t *)&s->bytes[MXCSR_OFFSET] &= mxcsr_mask; // a reserved bit set makes fxrstor fault
}
