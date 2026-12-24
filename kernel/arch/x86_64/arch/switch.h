#pragma once
#include <stdint.h>

void switch_context(uint64_t *old_rsp, uint64_t new_rsp); // switch.S
void thread_trampoline(void);                             // switch.S

// the stack switch_context expects of a new thread: RFLAGS, 6 saved registers, then the return address
static inline uint64_t switch_first_stack(void *top, void (*entry)(void *), void *arg)
{
    uint64_t *sp = top;
    *--sp = (uint64_t)thread_trampoline; // switch_context "returns" here
    *--sp = 0;                           // rbp
    *--sp = 0;                           // rbx
    *--sp = (uint64_t)entry;             // r12
    *--sp = (uint64_t)arg;               // r13
    *--sp = 0;                           // r14
    *--sp = 0;                           // r15
    *--sp = 0x2;                         // rflags: interrupts off (thread_trampoline turns them on), AC clear
    return (uint64_t)sp;
}
