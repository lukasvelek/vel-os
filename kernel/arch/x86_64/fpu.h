#pragma once
#include <stdint.h>

// x87/SSE register state as fxsave stores it: 512 bytes, 16-byte aligned.
// The kernel is built without SSE, so these registers always hold the user thread's values:
// the scheduler saves them when it switches away and loads the next thread's.
#define FPU_STATE_SIZE 512

struct fpu_state {
    uint8_t bytes[FPU_STATE_SIZE];
} __attribute__((aligned(16)));

extern struct fpu_state fpu_default; // what a new program starts with (fninit + default mxcsr)

void fpu_init_cpu(void); // turns on SSE on this cpu; the bsp also fills fpu_default
void fpu_sanitize(struct fpu_state *s); // clears mxcsr bits fxrstor would fault on (user-supplied state)

static inline void fpu_save(struct fpu_state *s)
{
    __asm__ volatile ("fxsave64 %0" : "=m"(*s));
}

static inline void fpu_restore(const struct fpu_state *s)
{
    __asm__ volatile ("fxrstor64 %0" : : "m"(*s));
}
