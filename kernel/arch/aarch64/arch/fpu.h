#pragma once
#include <stdint.h>

// The user's vector registers. The kernel is built without them (-mgeneral-regs-only), as on x86.
struct fpu_state {
    __uint128_t v[32];
    uint64_t fpsr, fpcr;
} __attribute__((aligned(16)));

extern struct fpu_state fpu_default; // all zeros

void fpu_save(struct fpu_state *s); // switch.S
void fpu_restore(const struct fpu_state *s);
static inline void fpu_sanitize(struct fpu_state *s) { (void)s; } // no value makes the load fault
